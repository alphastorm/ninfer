add_library(ninfer_checkpoint_store OBJECT
  checkpoint_identity.cpp
  session_checkpoint_snapshot.cpp
  session_checkpoint_store.cpp
  session_checkpoint_service.cpp
  automatic_checkpoint_queue.cpp)
ninfer_internal_includes(ninfer_checkpoint_store)
target_link_libraries(ninfer_checkpoint_store PUBLIC ninfer_checkpoint_io ninfer_sha256 ninfer::json)

add_library(ninfer_serve STATIC
  client_identity.cpp
  opaque_id.cpp
  http_transport.cpp
  request_validation.cpp
  openai_chat_request.cpp
  openai_chat_response.cpp
  openai_chat_http.cpp
  openai_common.cpp
  openai_responses_request.cpp
  openai_responses_state.cpp
  openai_responses_response.cpp
  anthropic_messages_request.cpp
  anthropic_messages_response.cpp
  anthropic_messages_http.cpp
  openai_responses_store.cpp
  translate.cpp
  generation_service.cpp
  serving_checkpoints.cpp
  request_events.cpp
  operational_log.cpp
  request_log.cpp
  observations.cpp
  monitor.cpp
  metrics.cpp
  http_server.cpp
  openai_responses_http.cpp
)
ninfer_internal_includes(ninfer_serve)
target_link_libraries(ninfer_serve
  PUBLIC ninfer_engine Threads::Threads ninfer::json ninfer::httplib ninfer_product_config
  PRIVATE ninfer_sha256 ninfer_media_acquire ninfer_product_logging ninfer_grammar CUDA::cudart ninfer_checkpoint_store)
