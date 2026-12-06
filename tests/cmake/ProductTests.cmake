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

# Real Qwen4 tokenizer, template, frontend identity, registry and serving attach
# projection without loading a GPU model or linking device operators.
set(identity_sources artifact/schema.cpp core/build_info.cpp models/registry.cpp models/common/frontend/chat_template.cpp
  models/common/frontend/resources.cpp models/common/frontend/digest.cpp models/common/frontend/media_cache.cpp
  models/common/frontend/output_resources.cpp models/common/frontend/output_session.cpp
  models/common/qwen/frontend/frontend.cpp models/common/qwen/frontend/output.cpp
  models/common/qwen/frontend/prompt_layout.cpp
  models/common/qwen/frontend/resources.cpp models/common/qwen/frontend/chat_template.cpp
  serve/serving_checkpoints.cpp serve/generation_service.cpp serve/client_identity.cpp)
list(TRANSFORM identity_sources PREPEND "${PROJECT_SOURCE_DIR}/src/")
ninfer_add_test(ninfer_checkpoint_attach_identity_test BOUNDED_HOST NEEDS_SOURCE_DIR
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../test_checkpoint_attach_identity.cpp"
          "${CMAKE_CURRENT_LIST_DIR}/../models/common/qwen/test_qwen4_frontend.cpp" ${identity_sources}
  LIBRARIES ninfer_checkpoint_store ninfer_durable_test_responses ninfer_product_config
            ninfer_runtime_support ninfer_jinja ninfer_grammar ninfer::httplib)
add_dependencies(ninfer_checkpoint_attach_identity_test ninfer_verify_build_source)
target_compile_options(ninfer_checkpoint_attach_identity_test PRIVATE -ffunction-sections -fdata-sections)
set_source_files_properties("${CMAKE_CURRENT_LIST_DIR}/../test_checkpoint_attach_identity.cpp"
  PROPERTIES COMPILE_OPTIONS "-fno-access-control")
target_link_options(ninfer_checkpoint_attach_identity_test PRIVATE "LINKER:--gc-sections")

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
foreach(case IN ITEMS tags order latest eviction restore delete replay_eviction replay_continuation routes receipts stop neutral)
  set(test ninfer_serving_checkpoint_${case}_test)
  add_test(NAME ${test} COMMAND ninfer_serving_checkpoints_test ${case})
  set_tests_properties(${test} PROPERTIES TIMEOUT 10)
  ninfer_bounded_host_test(${test} ninfer_serving_checkpoints_test)
endforeach()

# Exercise the production request and stream handlers; substitute only model
# execution and the native checkpoint transfer in this no-device executable.
get_target_property(serve_host_sources ninfer_serve SOURCES)
list(REMOVE_ITEM serve_host_sources openai_responses_store.cpp)
list(TRANSFORM serve_host_sources PREPEND "${PROJECT_SOURCE_DIR}/src/serve/")
add_library(ninfer_checkpoint_http_host STATIC ${serve_host_sources}
  "${CMAKE_CURRENT_LIST_DIR}/../fixtures/durable/host_generation.cpp")
ninfer_test_includes(ninfer_checkpoint_http_host)
target_compile_options(ninfer_checkpoint_http_host PRIVATE -ffunction-sections -fdata-sections)
target_link_libraries(ninfer_checkpoint_http_host PUBLIC ninfer_durable_test_responses
  ninfer_product_config ninfer_product_logging ninfer_media_acquire ninfer_runtime_support ninfer_grammar ninfer::httplib)
set_source_files_properties(
  "${CMAKE_CURRENT_LIST_DIR}/../test_checkpoint_http_completion.cpp"
  "${CMAKE_CURRENT_LIST_DIR}/../fixtures/durable/host_generation.cpp"
  PROPERTIES COMPILE_OPTIONS "-fno-access-control")
ninfer_add_test(ninfer_checkpoint_http_completion_test BOUNDED_HOST
  SOURCES "${CMAKE_CURRENT_LIST_DIR}/../test_checkpoint_http_completion.cpp"
  LIBRARIES ninfer_checkpoint_http_host ninfer_checkpoint_store)
target_link_options(ninfer_checkpoint_http_completion_test PRIVATE "LINKER:--gc-sections"
  "LINKER:--wrap=pthread_mutex_lock,--wrap=write,--wrap=close,--wrap=fsync,--wrap=renameat"
  "LINKER:--wrap=_ZN6ninfer7product13media_acquire13acquire_bytesERKNS1_6SourceERKNS1_6PolicyE")
foreach(case IN ITEMS media_data media_url sse_disconnect sse_retain_boundary sse_stop_latch sse_stop_insert)
  set(test ninfer_checkpoint_http_${case}_test)
  add_test(NAME ${test} COMMAND ninfer_checkpoint_http_completion_test ${case})
  set_tests_properties(${test} PROPERTIES TIMEOUT 10)
  ninfer_bounded_host_test(${test} ninfer_checkpoint_http_completion_test)
endforeach()
target_link_libraries(ninfer_session_checkpoint_service_test PRIVATE ninfer_checkpoint_http_host)
target_link_options(ninfer_session_checkpoint_service_test PRIVATE "LINKER:--gc-sections")
foreach(case IN ITEMS ingress_stop delete_last_name delete_replay_name eviction_before_ack eviction_after_ack late_proof_detach native_subset)
  set(test ninfer_checkpoint_${case}_test)
  add_test(NAME ${test} COMMAND ninfer_session_checkpoint_service_test ${case})
  set_tests_properties(${test} PROPERTIES TIMEOUT 8)
  ninfer_bounded_host_test(${test} ninfer_session_checkpoint_service_test)
endforeach()
