#include "serve/openai_common.h"
#include "serve/opaque_id.h"
#include "serve/request_validation.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <vector>
#include <string_view>
#include <utility>

namespace ninfer::serve {

using Json = nlohmann::json;

static std::optional<RequestJson> parse_custom_tool_format(const RequestJson& item) {
    if (!item.contains("format") || item.at("format").is_null()) { return std::nullopt; }
    const auto& format = item.at("format");
    if (!format.is_object() || !format.contains("type") || !format.at("type").is_string()) {
        bad_request("custom tool format must contain a string type", "tools");
    }
    const auto type = format.at("type").get<std::string>();
    if (type == "text") {
        if (format.size() != 1) {
            bad_request("custom text format has no options", "tools", "custom_tool_format_not_supported");
        }
        return RequestJson{{"type", "text"}};
    }
    if (type != "grammar") {
        bad_request("unsupported custom tool format", "tools", "custom_tool_format_not_supported");
    }
    for (const auto& [key, value] : format.items()) {
        (void)value;
        if (key != "type" && key != "syntax" && key != "definition") {
            bad_request("unsupported custom grammar field: " + key, "tools",
                        "custom_tool_format_not_supported");
        }
    }
    if (!format.contains("syntax") || !format.at("syntax").is_string()) {
        bad_request("custom grammar format must contain a string syntax", "tools");
    }
    const auto syntax = format.at("syntax").get<std::string>();
    if (syntax != "lark" && syntax != "regex") {
        bad_request("custom grammar syntax must be 'lark' or 'regex'", "tools",
                    "custom_tool_format_not_supported");
    }
    if (!format.contains("definition") || !format.at("definition").is_string() ||
        format.at("definition").get_ref<const std::string&>().empty()) {
        bad_request("custom grammar format must contain a non-empty string definition", "tools");
    }
    return RequestJson{{"type", "grammar"}, {"syntax", syntax}, {"definition", format.at("definition")}};
}

std::optional<RequestJson> parse_openai_custom_definition(const RequestJson& item, ToolDefinition& tool) {
    tool.kind = ToolKind::Custom;
    if (item.contains("description") && !item.at("description").is_null()) {
        if (!item.at("description").is_string()) {
            bad_request("custom tool description must be a string", "tools");
        }
        tool.description = item.at("description").get<std::string>();
    }
    auto format = parse_custom_tool_format(item);
    Json input{{"type", "string"}};
    if (format && format->at("type") == "grammar") {
        input["description"] = "Input must match this " + format->at("syntax").get<std::string>() +
                               " grammar:\n" + format->at("definition").get<std::string>();
    }
    tool.input_schema_json = Json{
        {"type", "object"}, {"properties", Json{{"input", std::move(input)}}},
        {"required", Json::array({"input"})}, {"additionalProperties", false}}.dump();
    return format;
}

bool parse_openai_prompt_cache_breakpoint(const RequestJson& value, std::string_view param) {
    if (!value.contains("prompt_cache_breakpoint") ||
        value.at("prompt_cache_breakpoint").is_null()) {
        return false;
    }
    const RequestJson& breakpoint = value.at("prompt_cache_breakpoint");
    if (!breakpoint.is_object() || !breakpoint.contains("mode") ||
        !breakpoint.at("mode").is_string() ||
        breakpoint.at("mode").get<std::string>() != "explicit") {
        bad_request("prompt_cache_breakpoint must be {mode:'explicit'}", std::string(param),
                    "invalid_cache_breakpoint");
    }
    return true;
}

OpenAIPromptCachePolicy parse_openai_prompt_cache_policy(const RequestJson& body) {
    auto require_string_hint = [&](const char* field, std::optional<std::size_t> maximum = {}) {
        if (!body.contains(field) || body.at(field).is_null()) { return; }
        if (!body.at(field).is_string()) {
            bad_request(std::string(field) + " must be a string", field);
        }
        if (maximum && body.at(field).get_ref<const std::string&>().size() > *maximum) {
            bad_request(std::string(field) + " must be at most " + std::to_string(*maximum) +
                            " characters",
                        field);
        }
    };
    require_string_hint("safety_identifier", 64U);
    require_string_hint("user");

    if (body.contains("prompt_cache_retention") && !body.at("prompt_cache_retention").is_null()) {
        if (!body.at("prompt_cache_retention").is_string()) {
            bad_request("prompt_cache_retention must be a string", "prompt_cache_retention");
        }
        const std::string value = body.at("prompt_cache_retention").get<std::string>();
        if (value != "in_memory" && value != "24h") {
            bad_request("prompt_cache_retention must be 'in_memory' or '24h'",
                        "prompt_cache_retention");
        }
    }

    OpenAIPromptCachePolicy policy;
    if (!body.contains("prompt_cache_options") || body.at("prompt_cache_options").is_null()) {
        return policy;
    }
    const RequestJson& options = body.at("prompt_cache_options");
    if (!options.is_object()) {
        bad_request("prompt_cache_options must be an object", "prompt_cache_options");
    }
    policy.automatic = OpenAIPromptCacheAutomatic::Requested;
    if (options.contains("mode") && !options.at("mode").is_null()) {
        if (!options.at("mode").is_string()) {
            bad_request("prompt_cache_options.mode must be a string", "prompt_cache_options");
        }
        const std::string mode = options.at("mode").get<std::string>();
        if (mode == "explicit") {
            policy.automatic = OpenAIPromptCacheAutomatic::Disabled;
        } else if (mode != "implicit") {
            bad_request("prompt_cache_options.mode must be 'implicit' or 'explicit'",
                        "prompt_cache_options");
        }
    }
    if (options.contains("ttl") && !options.at("ttl").is_null() &&
        (!options.at("ttl").is_string() || options.at("ttl").get<std::string>() != "30m")) {
        bad_request("prompt_cache_options.ttl must be '30m'", "prompt_cache_options");
    }
    return policy;
}

void apply_openai_prompt_cache_policy(GenerationRequest& request, OpenAIPromptCachePolicy policy) {
    std::vector<std::optional<CacheBoundary>*> explicit_boundaries;
    for (ToolDefinition& tool : request.tools) {
        if (tool.cache_boundary_after) {
            explicit_boundaries.push_back(&tool.cache_boundary_after);
        }
    }
    for (ChatTurn& turn : request.messages) {
        for (ContentPart& part : turn.content) {
            if (part.cache_boundary_after) {
                explicit_boundaries.push_back(&part.cache_boundary_after);
            }
        }
        if (turn.cache_boundary_after) {
            explicit_boundaries.push_back(&turn.cache_boundary_after);
        }
    }

    std::optional<CacheBoundary>* automatic_target = nullptr;
    for (auto turn = request.messages.rbegin(); turn != request.messages.rend(); ++turn) {
        if (!turn->tool_calls.empty()) {
            automatic_target = &turn->cache_boundary_after;
            break;
        }
        if (!turn->content.empty()) {
            automatic_target = &turn->content.back().cache_boundary_after;
            break;
        }
    }
    if (automatic_target == nullptr && !request.tools.empty()) {
        automatic_target = &request.tools.back().cache_boundary_after;
    }

    const bool automatic_enabled =
        policy.automatic != OpenAIPromptCacheAutomatic::Disabled && automatic_target != nullptr &&
        (automatic_target->has_value() ||
         explicit_boundaries.size() < kMaximumExplicitPromptCacheMarkers);
    const bool automatic_merges_explicit   = automatic_enabled && automatic_target->has_value();
    const std::size_t explicit_write_slots = !automatic_enabled || automatic_merges_explicit
                                                 ? kMaximumExplicitPromptCacheMarkers
                                                 : kMaximumExplicitPromptCacheMarkers - 1U;
    const std::size_t first_selected       = explicit_boundaries.size() > explicit_write_slots
                                                 ? explicit_boundaries.size() - explicit_write_slots
                                                 : 0U;
    for (std::size_t index = 0; index < explicit_boundaries.size(); ++index) {
        if (index < first_selected) {
            explicit_boundaries[index]->reset();
        } else {
            explicit_boundaries[index]->value().kind =
                ninfer::PromptCacheMarkerKind::SharedStablePrefix;
            explicit_boundaries[index]->value().evidence =
                ninfer::SharedCandidateEvidence::ExplicitBoundary;
        }
    }

    if (automatic_enabled) {
        const ninfer::SharedCandidateEvidence evidence =
            policy.automatic == OpenAIPromptCacheAutomatic::Default
                ? ninfer::SharedCandidateEvidence::DefaultAutomatic
                : ninfer::SharedCandidateEvidence::RequestedAutomatic;
        if (*automatic_target) {
            automatic_target->value().evidence |= evidence;
        } else {
            *automatic_target = CacheBoundary{.evidence = evidence};
        }
    }
    request.allow_engine_automatic_shared_prefixes =
        policy.automatic != OpenAIPromptCacheAutomatic::Disabled;
}

std::string make_models_list(const std::string& model_id, std::int64_t created,
                             std::uint32_t max_model_len) {
    // vLLM/llama.cpp-compatible discovery metadata for the configured per-request context limit.
    const Json payload = {{"object", "list"},
                          {"data", Json::array({Json{{"id", model_id},
                                                     {"object", "model"},
                                                     {"created", created},
                                                     {"owned_by", "ninfer"},
                                                     {"max_model_len", max_model_len}}})}};
    return payload.dump();
}

std::string make_model_object(const std::string& model_id, std::int64_t created,
                              std::uint32_t max_model_len) {
    // vLLM/llama.cpp-compatible discovery metadata for the configured per-request context limit.
    const Json payload = {{"id", model_id},
                          {"object", "model"},
                          {"created", created},
                          {"owned_by", "ninfer"},
                          {"max_model_len", max_model_len}};
    return payload.dump();
}

std::string make_error_body(const ApiError& error) {
    Json rendered     = {{"message", error.message}, {"type", error.type}};
    rendered["param"] = error.param.empty() ? Json(nullptr) : Json(error.param);
    rendered["code"]  = error.code.empty() ? Json(nullptr) : Json(error.code);
    return Json{{"error", std::move(rendered)}}.dump();
}

std::int64_t unix_time_now() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

void validate_openai_model(std::string_view requested, std::string_view available) {
    if (requested == available) { return; }
    ApiError error;
    error.status  = 404;
    error.type    = "invalid_request_error";
    error.param   = "model";
    error.code    = "model_not_found";
    error.message = "model '" + std::string(requested) + "' not found";
    throw ApiException(std::move(error));
}

std::string new_openai_chat_completion_id() { return new_opaque_id("chatcmpl-"); }

std::string new_openai_chat_tool_call_id() { return new_opaque_id("call_"); }

std::string new_openai_request_id() { return new_opaque_id("req_"); }

std::string new_openai_response_id() { return new_opaque_id("resp_"); }

std::string new_openai_response_item_id(std::string_view prefix) {
    return new_opaque_id(std::string(prefix) + "_");
}

} // namespace ninfer::serve
