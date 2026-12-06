#include "serve/http_server.h"
#include "serve/client_identity.h"
#include "serve/credential_compare.h"
#include "serve/opaque_id.h"
#include "serve/openai_chat.h"
#include "runtime/contract/request.h"

#include <nlohmann/json.hpp>

#include <iostream>
#include <string>
#include <thread>

namespace {

using namespace ninfer::serve;
using Json = nlohmann::json;
using ninfer::product::ServeOptions;

int check(bool condition, const char* message) {
    if (condition) { return 0; }
    std::cerr << message << '\n';
    return 1;
}

template <typename Action> ApiError error(Action action) {
    try { action(); }
    catch (const ApiException& exception) { return exception.error(); }
    return {.status = 0};
}
int no_entropy(unsigned char*, int) { return 0; }
int fixed_entropy(unsigned char* out, int length) {
    for (int i = 0; i < length; ++i) { out[i] = static_cast<unsigned char>(i); }
    return 1;
}
} // namespace

int main() {
    int failures = 0;
    const std::string session(64, 'a'), other(64, 'b');
    httplib::Request header;
    header.headers.emplace("X-NInfer-Session", session);
    failures += check(parse_client_session_header(header, true) == session,
                      "authenticated session header was not parsed");
    failures += check(error([&] { (void)parse_client_session_header(header, false); }).status == 401,
                      "session header did not require authentication");
    GenerationRequest identity;
    apply_client_session_header(header, true, identity);
    failures += check(identity.client_session_sha256 == session, "header did not bind Responses");
    identity.client_session_sha256 = other;
    failures += check(error([&] { apply_client_session_header(header, true, identity); }).code ==
                          "invalid_ninfer_identity", "conflicting body/header identities were accepted");
    header.headers.emplace("X-NInfer-Session", session);
    failures += check(error([&] { (void)parse_client_session_header(header, true); }).status == 400,
                      "duplicate session headers accepted");
    failures += check(error([&] { (void)parse_client_identity_sha256(std::string(64, 'A'), "ninfer_session"); }).status == 400,
                      "uppercase session digest accepted");
    failures += check(credential_equal("test-key", "test-key") &&
                          !credential_equal("test-key", "test-keY") &&
                          !credential_equal("test-key", "test-key-longer"),
                      "credential equality did not distinguish values and lengths");
    failures += check(matches_bearer_credential("\tbeAREr  test-key \t", "test-key") &&
                          !matches_bearer_credential("Bearer test-key-extra", "test-key") &&
                          !matches_bearer_credential("Bearertest-key", "test-key") &&
                          !matches_bearer_credential("Bearer ", ""),
                      "bearer parsing changed credential or whitespace semantics");

    failures += check(prompt_cache_key_session_sha256("session") ==
                          "488bad291dc503a116f3c408a545ff97861aaeed63ffe9a11686cf58f16eebbe",
                      "prompt-cache-key domain or terminating NUL changed");
    failures += check(authenticated_principal_scope("test-key") ==
                          "principal:befe7d16f64f80cd9d6526d92f1dcec2dcf46489a277f373d352fa90da838295" &&
                          !authenticated_principal_scope(""),
                      "bearer principal scope changed or anonymous scope was invented");
    const auto chat_body = RequestJson{{"model", "m"},
        {"messages", RequestJson::array({RequestJson{{"role", "user"}, {"content", "hi"}}})},
        {"prompt_cache_key", "session"}};
    auto keyed = parse_chat_completion_request(chat_body, {}).generation;
    failures += check(keyed.prompt_cache_session_sha256 == prompt_cache_key_session_sha256("session"),
                      "Chat did not hash prompt_cache_key at parsing");
    resolve_client_session(keyed, false, false);
    failures += check(!keyed.client_session_sha256 && !keyed.prompt_cache_session_sha256,
                      "unauthenticated key selected an ownership namespace");
    keyed = parse_chat_completion_request(chat_body, {}).generation;
    resolve_client_session(keyed, true, false);
    ninfer::ContextCacheHints hints;
    hints.update_session_index = false;
    apply_client_identity_cache_hints(keyed, true, hints);
    failures += check(hints.session_key == "http:" + *keyed.client_session_sha256 &&
                          hints.reuse_scope == hints.session_key && !hints.update_session_index,
                      "keyed store:false lost its private scope or advanced the session");
    keyed = parse_chat_completion_request(chat_body, {}).generation;
    failures += check(error([&] { resolve_client_session(keyed, true, true); }).param == "prompt_cache_key",
                      "Chat silently accepted prompt_cache_key alongside an unbound session header");
    auto conflicting = chat_body;
    conflicting["ninfer_session"] = session;
    keyed = parse_chat_completion_request(conflicting, {}).generation;
    failures += check(error([&] { resolve_client_session(keyed, true, false); }).status == 400,
                      "key and explicit body capability were accepted together");
    auto explicit_identity = chat_body;
    explicit_identity.erase("prompt_cache_key");
    explicit_identity["ninfer_request_id"] = session;
    keyed = parse_chat_completion_request(explicit_identity, {}).generation;
    failures += check(error([&] { require_authenticated_client_identity(keyed, false); }).status == 401,
                      "request correlation digest did not require authentication");
    for (const RequestJson value : {RequestJson(""), RequestJson(7), RequestJson::array()}) {
        auto invalid = chat_body;
        invalid["prompt_cache_key"] = value;
        failures += check(error([&] { (void)parse_chat_completion_request(invalid, {}); }).status == 400,
                          "invalid prompt_cache_key shape accepted");
    }

    failures += check(new_opaque_id_with_entropy("resp_", fixed_entropy) ==
                          "resp_000102030405060708090a0b0c0d0e0f",
                      "opaque identifier lost its full entropy encoding");
    bool entropy_refused = false;
    try { (void)new_opaque_id_with_entropy("resp_", no_entropy); }
    catch (const std::runtime_error&) { entropy_refused = true; }
    failures += check(entropy_refused, "failed cryptographic entropy used a predictable fallback");

    {
        httplib::Server server;
        register_checkpoint_routes(server, nullptr); // no checkpoint directory
        const int port = server.bind_to_any_port("127.0.0.1");
        if (port < 0) return check(false, "cannot bind checkpoint route test");
        std::thread worker([&] { server.listen_after_bind(); });
        server.wait_until_ready();
        httplib::Client client("127.0.0.1", port);
        const std::string base = "/v1/ninfer/checkpoints";
        const auto unavailable = [&](const httplib::Result& result) {
            const auto body = result ? Json::parse(result->body, nullptr, false) : Json();
            return result && result->status == 503 && body.is_object() && body.contains("error") &&
                body["error"].value("code", "") == "checkpoints_unavailable" &&
                result->get_header_value("Cache-Control") == "no-store";
        };
        failures += check(unavailable(client.Get(base + "/status")) &&
            unavailable(client.Get(base + "/" + session + "/status")) &&
            unavailable(client.Post(base, "{}", "application/json")) &&
            unavailable(client.Delete(base)) && unavailable(client.Delete(base + "/" + session)),
            "disabled checkpoints must return an explicit, non-cacheable unavailable result on every route");
        server.stop();
        worker.join();
    }
    ServeOptions options;
    options.max_request_bytes = 1234;

    const auto conflicting_options = ninfer::serve::request_error_to_api_error(
        ninfer::RequestError(ninfer::RequestErrorKind::ConflictingPromptOptions,
                             "conflicting thinking options", "reasoning_effort"));
    failures += check(conflicting_options.status == 400 &&
                          conflicting_options.code == "conflicting_template_option" &&
                          conflicting_options.param == "reasoning_effort",
                      "Frontend option conflict lost its public error classification");
    const auto continuation = ninfer::serve::request_error_to_api_error(
        ninfer::RequestError(ninfer::RequestErrorKind::UnsupportedPromptContinuation,
                             "thinking cannot continue assistant content"));
    failures += check(continuation.status == 400 &&
                          continuation.code == "assistant_prefill_not_supported" &&
                          continuation.param == "messages",
                      "Frontend continuation rejection lost its public error classification");
    const auto combination = ninfer::serve::request_error_to_api_error(
        ninfer::RequestError(ninfer::RequestErrorKind::UnsupportedOutputCombination,
                             "incompatible output options"),
        "structured_outputs.regex");
    const auto tools_stop = ninfer::serve::request_error_to_api_error(
        ninfer::RequestError(ninfer::RequestErrorKind::UnsupportedOutputCombination,
                             "incompatible output options", "stop"));
    failures +=
        check(combination.status == 400 && combination.param == "structured_outputs.regex" &&
                  tools_stop.status == 400 && tools_stop.param == "stop",
              "Frontend output-combination rejection lost the source request field");

    const ninfer::serve::ApiError media_budget = ninfer::serve::request_error_to_api_error(
        ninfer::RequestError(ninfer::RequestErrorKind::MediaBudgetExceeded,
                             "vision tokens exceed processor budget"));
    failures += check(media_budget.status == 400 && media_budget.code == "media_budget_exceeded",
                      "media resource rejection did not map to HTTP 400");
    const ninfer::serve::ApiError invalid_media = ninfer::serve::request_error_to_api_error(
        ninfer::RequestError(ninfer::RequestErrorKind::InvalidMedia, "failed to open media"));
    failures += check(invalid_media.status == 400 && invalid_media.code == "invalid_media" &&
                          invalid_media.param == "messages",
                      "invalid media did not retain its client-input classification");
    const ninfer::serve::ApiError context_limit = ninfer::serve::request_error_to_api_error(
        ninfer::RequestError(ninfer::RequestErrorKind::ContextLengthExceeded,
                             ninfer::runtime::context_length_error_message(200, 128)));
    failures +=
        check(context_limit.status == 400 && context_limit.code == "context_length_exceeded" &&
                  context_limit.message == "maximum context length is 128 tokens, but the "
                                           "prepared prompt has 200 tokens",
              "context rejection lost its HTTP classification or capacity details");
    const ninfer::serve::ApiError thinking_capacity = ninfer::serve::request_error_to_api_error(
        ninfer::RequestError(ninfer::RequestErrorKind::ThinkingBudgetCapacityInsufficient,
                             "thinking control suffix does not fit"));
    failures += check(thinking_capacity.status == 400 &&
                          thinking_capacity.code == "thinking_budget_capacity_insufficient" &&
                          thinking_capacity.param.empty(),
                      "thinking budget capacity error mapping mismatch");
    const ninfer::serve::ApiError cancelled =
        ninfer::serve::request_error_to_api_error(ninfer::RequestError(
            ninfer::RequestErrorKind::Cancelled, "request cancelled during preparation"));
    failures += check(cancelled.status == 499 && cancelled.code == "client_disconnected" &&
                          cancelled.param.empty(),
                      "preparation cancellation did not retain its HTTP classification");

    failures +=
        check(ninfer::serve::matches_bearer_credential("Bearer secret", "secret") &&
                  ninfer::serve::matches_bearer_credential("bearer secret", "secret") &&
                  ninfer::serve::matches_bearer_credential("\tBEARER   secret\t", "secret"),
              "valid Bearer credentials were rejected because of scheme case or whitespace");
    failures += check(!ninfer::serve::matches_bearer_credential("Basic secret", "secret") &&
                          !ninfer::serve::matches_bearer_credential("Bearer wrong", "secret") &&
                          !ninfer::serve::matches_bearer_credential("Bearersecret", "secret") &&
                          !ninfer::serve::matches_bearer_credential("Bearer secret", ""),
                      "invalid Bearer credentials were accepted");

    httplib::Request messages_request;
    messages_request.path = "/v1/messages";
    httplib::Response messages_response;
    messages_response.status = 400;
    const auto initial_messages_result =
        ninfer::serve::handle_unrendered_http_error(options, messages_request, messages_response);
    const std::string messages_request_id = messages_response.get_header_value("request-id");
    failures += check(initial_messages_result == httplib::Server::HandlerResponse::Unhandled &&
                          messages_response.body.empty() && messages_request_id.starts_with("req_"),
                      "Anthropic HTTP request ID was not established before error rendering");
    messages_response.status = 413;
    const auto messages_result =
        ninfer::serve::handle_unrendered_http_error(options, messages_request, messages_response);
    const Json messages_body = Json::parse(messages_response.body);
    failures += check(messages_result == httplib::Server::HandlerResponse::Handled &&
                          messages_body.at("type") == "error" &&
                          messages_body.at("error").at("type") == "request_too_large" &&
                          messages_body.at("request_id").get<std::string>().starts_with("req_") &&
                          messages_body.at("request_id") == messages_request_id &&
                          messages_response.get_header_value_count("request-id") == 1 &&
                          messages_response.get_header_value("request-id") ==
                              messages_body.at("request_id").get<std::string>() &&
                          !messages_response.has_header("x-request-id") &&
                          messages_body.at("error").at("message").get<std::string>().find(
                              "1234 bytes") != std::string::npos,
                      "empty Anthropic 413 did not become a payload-limit error");

    httplib::Request openai_request;
    openai_request.path = "/v1/responses";
    httplib::Response openai_response;
    openai_response.status = 413;
    const auto openai_result =
        ninfer::serve::handle_unrendered_http_error(options, openai_request, openai_response);
    const Json openai_body = Json::parse(openai_response.body);
    failures += check(openai_result == httplib::Server::HandlerResponse::Handled &&
                          openai_body.at("error").at("code") == "request_too_large" &&
                          openai_response.get_header_value_count("x-request-id") == 1 &&
                          openai_response.get_header_value("x-request-id").starts_with("req_") &&
                          openai_body.at("error").at("message").get<std::string>().find(
                              "1234 bytes") != std::string::npos,
                      "empty OpenAI 413 did not become a payload-limit error");

    httplib::Request missing_messages_request;
    missing_messages_request.path = "/v1/messages/missing";
    httplib::Response missing_messages_response;
    missing_messages_response.status = 404;
    missing_messages_response.set_header("request-id", "req_existing");
    const auto missing_messages_result = ninfer::serve::handle_unrendered_http_error(
        options, missing_messages_request, missing_messages_response);
    const Json missing_messages_body = Json::parse(missing_messages_response.body);
    failures +=
        check(missing_messages_result == httplib::Server::HandlerResponse::Handled &&
                  missing_messages_response.status == 404 &&
                  missing_messages_body.at("error").at("type") == "not_found_error" &&
                  missing_messages_body.at("request_id").get<std::string>().starts_with("req_") &&
                  missing_messages_body.at("request_id") == "req_existing" &&
                  missing_messages_response.get_header_value_count("request-id") == 1 &&
                  missing_messages_response.get_header_value("request-id") ==
                      missing_messages_body.at("request_id").get<std::string>(),
              "missing Anthropic resource did not use the protocol error envelope");

    httplib::Response authored_messages_response;
    authored_messages_response.status = 413;
    authored_messages_response.set_header("request-id", "req_authored");
    authored_messages_response.set_content(
        R"({"type":"error","error":{"type":"request_too_large"},"request_id":"req_authored"})",
        "application/json");
    const std::string authored_messages_body = authored_messages_response.body;
    const auto authored_messages_result      = ninfer::serve::handle_unrendered_http_error(
        options, messages_request, authored_messages_response);
    failures +=
        check(authored_messages_result == httplib::Server::HandlerResponse::Unhandled &&
                  authored_messages_response.body == authored_messages_body &&
                  authored_messages_response.get_header_value_count("request-id") == 1 &&
                  authored_messages_response.get_header_value("request-id") == "req_authored",
              "application-authored Anthropic error or its request ID was overwritten");

    httplib::Response authored_response;
    authored_response.status = 413;
    authored_response.set_header("x-request-id", "req_existing");
    authored_response.set_content(R"({"error":{"code":"application_error"}})", "application/json");
    const std::string authored_body = authored_response.body;
    const auto authored_result =
        ninfer::serve::handle_unrendered_http_error(options, openai_request, authored_response);
    failures += check(authored_result == httplib::Server::HandlerResponse::Unhandled &&
                          authored_response.body == authored_body &&
                          authored_response.get_header_value_count("x-request-id") == 1 &&
                          authored_response.get_header_value("x-request-id") == "req_existing",
                      "application-authored 413 or its request ID was overwritten");

    httplib::Response other_response;
    other_response.status = 400;
    const auto other_result =
        ninfer::serve::handle_unrendered_http_error(options, openai_request, other_response);
    failures += check(other_result == httplib::Server::HandlerResponse::Unhandled &&
                          other_response.body.empty(),
                      "non-413 response was changed by the payload-limit handler");

    if (failures == 0) { std::cout << "ok\n"; }
    return failures == 0 ? 0 : 1;
}
