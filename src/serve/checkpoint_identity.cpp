#include "serve/checkpoint_identity.h"

#include "models/common/context/durable_layout.h"

#include <algorithm>
#include <bit>
#include <cerrno>
#include <set>
#include <utility>

namespace ninfer::serve {
namespace {
using Json = nlohmann::json;
using Reason = runtime::DurableReason;

std::span<const std::byte> bytes(std::string_view text) noexcept {
    return std::as_bytes(std::span(text.data(), text.size()));
}

bool known(std::string_view value) noexcept {
    return !value.empty() && value != "unknown" && value != "UNKNOWN" &&
           value.find('\0') == std::string_view::npos;
}

bool is_name(std::string_view value, std::initializer_list<std::string_view> names) {
    return std::find(names.begin(), names.end(), value) != names.end();
}

Json projection(const Json& value) {
    return {{"engine", value.at("engine")}, {"frontend", value.at("frontend")},
            {"model", value.at("model")}, {"native_layout", value.at("native_layout")},
            {"responses", value.at("responses")}};
}

Json fingerprint_json(const runtime::RuntimeFingerprintV2& v) {
    return {
        {"artifact_type", runtime::kRuntimeFingerprintArtifact},
        {"schema_version", runtime::kRuntimeFingerprintVersion},
        {"build", {{"upstream_base_sha", v.build.upstream_base_sha},
            {"patch_stack_sha", v.build.patch_stack_sha}, {"source_dirty", v.build.source_dirty},
            {"build_profile", v.build.build_profile}, {"build_type", v.build.build_type},
            {"binary_sha256", v.build.binary_sha256}, {"platform", v.build.platform},
            {"cxx_compiler", v.build.cxx_compiler}, {"cuda_compiler", v.build.cuda_compiler},
            {"cuda_toolkit", v.build.cuda_toolkit}, {"cuda_architecture", v.build.cuda_architecture}}},
        {"model", {{"artifact_sha256", v.model.artifact_sha256},
            {"architecture", v.model.architecture}, {"model_id", v.model.model_id},
            {"weights_id", v.model.weights_id}}},
        {"frontend", {{"template_sha256", v.frontend.template_sha256},
            {"tokenizer_sha256", v.frontend.tokenizer_sha256},
            {"resources_sha256", v.frontend.resources_sha256},
            {"vision_preprocessing", v.frontend.vision_preprocessing},
            {"parser_codec", v.frontend.parser_codec}, {"identity_codec", v.frontend.identity_codec}}},
        {"native_layout", v.native_layout},
        {"engine", {{"max_context", v.engine.max_context}, {"context_capacity_bytes", v.engine.context_capacity_bytes},
            {"kv_dtype", v.engine.kv_dtype}, {"linear_state_dtype", v.engine.linear_state_dtype}, {"max_concurrency", v.engine.max_concurrency},
            {"prefill_chunk", v.engine.prefill_chunk},
            {"speculative_backend", v.engine.speculative_backend}, {"draft_window", v.engine.draft_window},
            {"length_policy", v.engine.length_policy}, {"proposal_head", v.engine.proposal_head}, {"enable_vision", v.engine.enable_vision},
            {"use_cuda_graph", v.engine.use_cuda_graph},
            {"fp32_head_logits", v.engine.fp32_head_logits}}},
        {"responses", {{"codec", v.responses.codec}}},
        {"deployment", {{"profile", v.deployment.profile},
            {"effective_config_sha256", v.deployment.effective_config_sha256}}},
    };
}

void check_layout(const runtime::DurableNativeLayout& layout, const Json& doc,
                  std::string_view backend) {
    const auto require = [](bool ok) {
        if (!ok) throw std::invalid_argument("invalid loaded checkpoint layout");
    };
    require(layout.continuation_codec == "qwen4-checkpoint-set/1" && layout.state_bytes &&
            std::has_single_bit(layout.state_alignment) && !layout.state_fields.empty() &&
            layout.state_bytes % layout.state_alignment == 0 &&
            layout.pools.size() == (backend == "mtp" ? 2 : 1) &&
            layout.draft_ring.size() == (backend == "dflash2" ? 1 : 0));
    for (const auto& field : layout.state_fields) {
        require(known(field.role) && known(field.dtype) && field.layers && field.bytes &&
                std::has_single_bit(field.alignment) && field.offset % field.alignment == 0 &&
                field.offset <= layout.state_bytes && field.bytes <= layout.state_bytes - field.offset &&
                std::all_of(field.shape.begin(), field.shape.end(), [](auto value) { return value != 0; }));
        const auto remaining = layout.state_bytes - field.offset - field.bytes;
        require(field.layers == 1 || (field.layer_stride >= field.bytes &&
                                      field.layer_stride <= remaining / (field.layers - 1)));
    }
    for (const auto& ring : layout.draft_ring) {
        require(ring.capacity && ring.padded_capacity >= ring.capacity && ring.layers &&
                ring.kv_heads && ring.head_dim && known(ring.storage_type) && ring.bytes &&
                ring.offset <= layout.state_bytes && ring.bytes <= layout.state_bytes - ring.offset);
    }
    const Json state{{"state_alignment", doc.at("state_alignment")}, {"state_bytes", doc.at("state_bytes")},
                     {"state_fields", doc.at("state_fields")}, {"draft_ring", doc.at("draft_ring")}};
    require(checkpoint_sha256(bytes(state.dump())) == layout.state_layout_sha256);
    for (std::size_t id = 0; id < layout.pools.size(); ++id) {
        const auto& pool = layout.pools[id];
        require(pool.pool_id == id && pool.name == (id ? "mtp" : "main") &&
                known(pool.storage_type) && pool.layers && pool.tokens_per_page && pool.kv_heads &&
                pool.head_dim && !pool.planes.empty() && std::has_single_bit(pool.alignment) &&
                pool.page_bytes && pool.page_bytes == pool.host_serialization_stride &&
                pool.page_bytes % pool.alignment == 0);
        for (const auto& plane : pool.planes)
            require(is_name(plane.role, {"key", "value", "key_scale", "value_scale", "index_key"}) &&
                    known(plane.dtype) && plane.layer < pool.layers && plane.leading_extent &&
                    plane.head_extent && plane.tokens_per_row && plane.row_stride && plane.head_stride &&
                    std::has_single_bit(plane.alignment) && plane.offset % plane.alignment == 0 &&
                    plane.offset < pool.page_bytes);
        Json encoded = doc.at("pools").at(id);
        encoded.erase("layout_sha256");
        require(checkpoint_sha256(bytes(encoded.dump())) == pool.layout_sha256);
    }
}


[[nodiscard]] bool schema_key(std::string_view token) noexcept {
    std::size_t position = 0;
    for (const unsigned char expected : std::string_view("schema_version")) {
        if (position == token.size()) { return false; }
        unsigned value = static_cast<unsigned char>(token[position++]);
        if (value == '\\') {
            // Only \u escapes can encode the ASCII letters/underscore in this key.
            if (token.size() - position < 5 || token[position++] != 'u') { return false; }
            value = 0;
            for (unsigned digit = 0; digit != 4; ++digit) {
                const auto byte = static_cast<unsigned char>(token[position++]);
                unsigned hex;
                if (byte >= '0' && byte <= '9') { hex = byte - '0'; }
                else if (byte >= 'a' && byte <= 'f') { hex = byte - 'a' + 10; }
                else if (byte >= 'A' && byte <= 'F') { hex = byte - 'A' + 10; }
                else { return false; }
                value = value * 16 + hex;
            }
        }
        if (value != expected) { return false; }
    }
    return position == token.size();
}

// Refusal-only envelope probe over the already bounded bytes. Skip strings/nesting lexically,
// without a JSON DOM, interpreting no field except a top-level schema_version integer. Forgery
// can only refuse an import here; >=3 and unrecognized envelopes still require MAC verification.
[[nodiscard]] bool legacy_schema_envelope(std::string_view text) noexcept {
    if (text.starts_with("\xef\xbb\xbf")) { text.remove_prefix(3); }
    const auto whitespace = [](char byte) {
        return byte == ' ' || byte == '\t' || byte == '\r' || byte == '\n';
    };
    const auto skip_space = [&](std::size_t& position) {
        while (position != text.size() && whitespace(text[position])) { ++position; }
    };
    std::size_t position = 0;
    skip_space(position);
    if (position == text.size() || text[position++] != '{') { return false; }
    std::size_t depth = 1;
    bool seen = false;
    bool legacy = false;
    while (position != text.size()) {
        const char byte = text[position++];
        if (byte == '"') {
            const std::size_t begin = position;
            while (position != text.size() && text[position] != '"') {
                if (text[position] == '\\') {
                    if (++position == text.size()) { return false; }
                }
                ++position;
            }
            if (position == text.size()) { return false; }
            const auto token = text.substr(begin, position - begin);
            ++position;
            if (depth != 1) { continue; }
            std::size_t scalar = position;
            skip_space(scalar);
            if (scalar == text.size() || text[scalar++] != ':' || !schema_key(token)) {
                continue;
            }
            if (seen) return false;
            seen = true;
            skip_space(scalar);
            const bool negative = scalar != text.size() && text[scalar] == '-';
            if (negative) { ++scalar; }
            const std::size_t digits = scalar;
            while (scalar != text.size() && text[scalar] >= '0' && text[scalar] <= '9') {
                ++scalar;
            }
            const std::size_t count = scalar - digits;
            if (count == 0 || (count > 1 && text[digits] == '0')) { return false; }
            skip_space(scalar);
            if (scalar == text.size() || (text[scalar] != ',' && text[scalar] != '}')) {
                return false;
            }
            legacy = negative || (count == 1 && text[digits] <= '2');
        }
        if (byte == '{' || byte == '[') { ++depth; }
        else if (byte == '}' || byte == ']') {
            if (--depth == 0) {
                skip_space(position);
                return legacy && byte == '}' && position == text.size();
            }
        }
    }
    return false;
}

} // namespace

Reason checkpoint_io_reason(const std::error_code& error) noexcept {
    if (error == std::errc::no_space_on_device ||
        (error.value() == EDQUOT && (error.category() == std::generic_category() ||
                                   error.category() == std::system_category())))
        return Reason::Capacity;
    return Reason::IoUnavailable;
}

bool checkpoint_integrity_failure(Reason reason) noexcept {
    switch (reason) {
    case Reason::OriginMacMismatch:
    case Reason::InvalidManifest:
    case Reason::InvalidIndex:
    case Reason::PayloadSizeMismatch:
    case Reason::PayloadDigestMismatch: return true;
    default: return false;
    }
}

bool checkpoint_digest(std::string_view value, std::size_t length) noexcept {
    return value.size() == length && std::all_of(value.begin(), value.end(), [](unsigned char byte) {
        return (byte >= '0' && byte <= '9') || (byte >= 'a' && byte <= 'f');
    });
}

bool checkpoint_response_id(std::string_view id) noexcept {
    return !id.empty() && id.size() <= 256 && id.find('\0') == std::string_view::npos;
}

std::string checkpoint_sha256(std::span<const std::byte> data) {
    return crypto::sha256_hex(crypto::sha256(data));
}

crypto::Sha256Digest derive_checkpoint_origin_key(std::string_view bearer) {
    if (bearer.empty()) throw std::invalid_argument("durable serving requires an origin key");
    return crypto::hmac_sha256(bytes(bearer), bytes(runtime::kDurableOriginKeyDomain));
}

std::string checkpoint_manifest_mac(const crypto::Sha256Digest& key, std::string_view data) {
    return crypto::sha256_hex(crypto::hmac_sha256(std::as_bytes(std::span(key)), bytes(data)));
}

bool checkpoint_mac_matches(const crypto::Sha256Digest& key, std::string_view data,
                            std::string_view recorded) {
    if (recorded.size() != 64) return false;
    const auto expected = checkpoint_manifest_mac(key, data);
    unsigned difference = 0;
    for (std::size_t i = 0; i < expected.size(); ++i)
        difference |= static_cast<unsigned char>(expected[i]) ^ static_cast<unsigned char>(recorded[i]);
    return difference == 0;
}

bool checkpoint_legacy_envelope(std::string_view bounded_bytes) noexcept {
    return legacy_schema_envelope(bounded_bytes);
}

nlohmann::json parse_canonical_checkpoint_json(std::string_view text) {
    std::vector<std::set<std::string>> object_keys;
    const auto check = [&](int depth, nlohmann::json::parse_event_t event,
                            nlohmann::json& value) {
        // No v3 schema has recursively nested object fields.
        if (depth > 64) { throw CheckpointFailure(Reason::InvalidManifest, "checkpoint metadata nesting is invalid"); }
        if (event == nlohmann::json::parse_event_t::object_start) {
            object_keys.emplace_back();
        } else if (event == nlohmann::json::parse_event_t::key) {
            const auto& key = value.get_ref<const std::string&>();
            if (object_keys.empty() ||
                !std::all_of(key.begin(), key.end(),
                             [](unsigned char byte) { return byte < 128; }) ||
                !object_keys.back().insert(key).second) {
                throw CheckpointFailure(Reason::InvalidManifest, "checkpoint metadata has invalid or duplicate keys");
            }
        } else if (event == nlohmann::json::parse_event_t::object_end) {
            object_keys.pop_back();
        } else if (event == nlohmann::json::parse_event_t::value && value.is_number_float()) {
            throw CheckpointFailure(Reason::InvalidManifest, "checkpoint metadata contains a floating-point value");
        }
        return true;
    };
    nlohmann::json value = nlohmann::json::parse(text, check);
    if (value.dump() != text) {
        throw CheckpointFailure(Reason::InvalidManifest, "checkpoint metadata is not canonical JSON");
    }
    return value;
}

CheckpointIdentity::CheckpointIdentity(runtime::RuntimeFingerprintV2 effective)
    : value_(std::move(effective)) {
    const auto& b = value_.build;
    const auto& f = value_.frontend;
    const auto& e = value_.engine;
    const auto& m = value_.model;
    if (b.source_dirty || !checkpoint_digest(b.upstream_base_sha, 40) ||
        !checkpoint_digest(b.patch_stack_sha, 40) || !checkpoint_digest(b.binary_sha256) ||
        b.platform != "linux" || !known(b.build_profile) || !known(b.build_type) ||
        !known(b.cxx_compiler) || !known(b.cuda_compiler) || !known(b.cuda_toolkit) ||
        !known(b.cuda_architecture) || !checkpoint_digest(m.artifact_sha256) ||
        m.architecture != "qwen4" || !known(m.model_id) || !known(m.weights_id) ||
        !checkpoint_digest(f.template_sha256) || !checkpoint_digest(f.tokenizer_sha256) ||
        !checkpoint_digest(f.resources_sha256) || f.parser_codec != "qwen4-parser/1" ||
        f.identity_codec != "qwen4-identity/1" ||
        (e.enable_vision ? !checkpoint_digest(f.vision_preprocessing) : f.vision_preprocessing != "disabled") ||
        !e.max_context || !e.context_capacity_bytes || !e.max_concurrency || !e.prefill_chunk ||
        !is_name(e.linear_state_dtype, {"fp32", "bf16"}) ||
        !is_name(e.kv_dtype, {"bf16", "int8", "fp8", "nvfp4", "k8v4"}) ||
        !is_name(e.speculative_backend, {"none", "mtp", "dflash2"}) ||
        !is_name(e.length_policy, {"adaptive", "fixed"}) ||
        !is_name(e.proposal_head, {"full", "optimized"}) || e.fp32_head_logits ||
        ((e.speculative_backend == "none") != (e.draft_window == 0)) || !known(value_.deployment.profile))
        throw std::invalid_argument("incomplete or unknown effective checkpoint identity");
    value_.responses.codec = kResponseStoreSnapshotCodec;
    json_ = fingerprint_json(value_);
    check_layout(value_.native_layout, json_.at("native_layout"), e.speculative_backend);
    value_.deployment.effective_config_sha256 = checkpoint_sha256(bytes(projection(json_).dump()));
    json_["deployment"]["effective_config_sha256"] = value_.deployment.effective_config_sha256;
}

} // namespace ninfer::serve
