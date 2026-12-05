# Build the single-rank Session, codec and Engine fixture's frontend without dragging device
# operators into the bounded host lane. The test executor and memory supply the rank boundary.
set(checkpoint_host_sources
  registry.cpp common/qwen/frontend/frontend.cpp common/qwen/frontend/chat_template.cpp
  common/qwen/frontend/output.cpp common/qwen/frontend/prompt_layout.cpp
  common/qwen/frontend/tool_call_parser.cpp common/qwen/frontend/tool_contract.cpp
  common/qwen/frontend/tool_grammar.cpp common/qwen/frontend/tool_name_constraint.cpp
  common/context/directory.cpp common/context/directory/records.cpp common/context/directory/state.cpp
  common/context/directory/pages.cpp common/context/directory/history.cpp common/context/prefix.cpp
  common/context/durable_codec.cpp common/context/durable_identity.cpp common/context/durable_stream.cpp
  common/context/durable_export.cpp common/context/durable_import.cpp common/context/request_ledger.cpp
  common/context/work.cpp common/frontend/chat_template.cpp common/frontend/digest.cpp
  common/frontend/media_cache.cpp common/frontend/resources.cpp common/frontend/output_resources.cpp
  common/frontend/output_session.cpp common/frontend/tools.cpp
  common/batch.cpp common/bindings.cpp common/weights.cpp common/token_input.cpp common/moe/weights.cpp
  common/dflash/config.cpp common/dflash/weights.cpp common/vision/resources.cpp common/vision/window.cpp
  common/qwen/vision/control.cpp common/qwen/vision/parameters.cpp common/qwen/frontend/resources.cpp
  common/speculative/calibration.cpp common/speculative/controller.cpp common/speculative/cost_model.cpp
  common/speculative/growth.cpp common/speculative/round_plan.cpp
  qwen4/config.cpp qwen4/definition.cpp qwen4/load/weights.cpp qwen4/ple/parameters.cpp qwen4/startup.cpp qwen4/work.cpp
  qwen4/session/planning.cpp qwen4/session/request.cpp qwen4/session/session.cpp qwen4/session/context.cpp
  qwen4/session/context_execution.cpp qwen4/session/checkpoints.cpp qwen4/session/reclaim.cpp
  qwen4/session/execution.cpp qwen4/session/commit.cpp qwen4/session/scoring.cpp
  qwen4/session/durable_metadata.cpp qwen4/session/durable.cpp)
list(TRANSFORM checkpoint_host_sources PREPEND "${PROJECT_SOURCE_DIR}/src/models/")
# Keep the transaction publication invariant active in the bounded host contracts,
# including when the product preset defines NDEBUG.
set_property(SOURCE "${PROJECT_SOURCE_DIR}/src/models/common/context/directory.cpp"
  APPEND PROPERTY COMPILE_OPTIONS -UNDEBUG)
add_library(ninfer_qwen4_checkpoint_host STATIC ${checkpoint_host_sources})
ninfer_internal_includes(ninfer_qwen4_checkpoint_host)
target_include_directories(ninfer_qwen4_checkpoint_host PRIVATE ${PROJECT_SOURCE_DIR}/third_party/xgrammar/cpp)
target_include_directories(ninfer_qwen4_checkpoint_host SYSTEM PRIVATE
  ${PROJECT_SOURCE_DIR}/third_party/xgrammar/3rdparty/picojson)
target_compile_options(ninfer_qwen4_checkpoint_host PRIVATE -ffunction-sections -fdata-sections)
target_link_libraries(ninfer_qwen4_checkpoint_host PUBLIC ninfer_core ninfer_artifact ninfer_text
  ninfer_runtime_support ninfer_sha256 ninfer_grammar ninfer::json
  PRIVATE ninfer_jinja ninfer_xgrammar)
target_link_libraries(ninfer_qwen4_packed_prefill_test PRIVATE ninfer_qwen4_checkpoint_host)
target_link_options(ninfer_qwen4_packed_prefill_test PRIVATE "LINKER:--gc-sections")
