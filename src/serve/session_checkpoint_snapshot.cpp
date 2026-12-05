#include "serve/session_checkpoint_snapshot.h"

#include "serve/checkpoint_identity.h"

#include <array>
#include <bit>
#include <ostream>
#include <utility>

namespace ninfer::serve {
namespace {

using Json = nlohmann::json;
using Reason = runtime::DurableReason;
using product::media_acquire::SourceKind;

[[noreturn]] void invalid_snapshot() {
    throw CheckpointFailure(Reason::InvalidManifest, "invalid Responses checkpoint snapshot");
}

std::uint64_t number(const Json& value, std::uint64_t maximum = UINT64_MAX) {
    if (!value.is_number_unsigned() || value.get<std::uint64_t>() > maximum) invalid_snapshot();
    return value.get<std::uint64_t>();
}

// Emit directly from the live view. An oversized envelope or media part never allocates
// another payload copy or grows the output past the configured staging capacity.
class SnapshotOutput : private std::streambuf {
public:
    explicit SnapshotOutput(std::size_t limit) : limit_(limit), json_sink_(this) {
        json_sink_.exceptions(std::ios::badbit | std::ios::failbit);
    }
    std::vector<std::uint8_t> finish() && { return std::move(bytes_); }
    void map(std::size_t size) { head(5, size); }
    void array(std::size_t size) { head(4, size); }
    void integer(std::uint64_t number) { head(0, number); }
    void flag(bool value) { head(7, value ? 21 : 20); }
    void null() { head(7, 22); }
    void text(std::string_view text) {
        head(3, text.size());
        if (!text.empty()) append(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
    }
    void binary(std::span<const std::uint8_t> bytes) {
        head(2, bytes.size());
        if (!bytes.empty()) append(bytes.data(), bytes.size());
    }
    void json(const Json& value) { Json::to_cbor(value, json_sink_); }

private:
    void head(unsigned major, std::uint64_t arg) {
        std::array<std::uint8_t, 9> encoded{};
        encoded[0] = static_cast<std::uint8_t>(major << 5);
        unsigned width = 0;
        if (arg < 24) encoded[0] |= static_cast<std::uint8_t>(arg);
        else {
            width = arg <= UINT8_MAX ? 1U : arg <= UINT16_MAX ? 2U : arg <= UINT32_MAX ? 4U : 8U;
            encoded[0] |= static_cast<std::uint8_t>(24U + std::countr_zero(width));
            for (unsigned i = 0; i < width; ++i) encoded[width - i] = static_cast<std::uint8_t>(arg >> (8U * i));
        }
        append(encoded.data(), width + 1U);
    }
    void append(const std::uint8_t* data, std::size_t size) {
        if (size > limit_ - bytes_.size())
            throw CheckpointFailure(Reason::StagingLimit, "Responses checkpoint exceeds staging budget");
        const auto required = bytes_.size() + size;
        if (required > bytes_.capacity()) {
            const auto cap = bytes_.capacity();
            bytes_.reserve(std::max(required, cap > limit_ / 2 ? limit_ : cap * 2));
        }
        bytes_.insert(bytes_.end(), data, data + size);
    }
    int_type overflow(int_type byte) override {
        if (traits_type::eq_int_type(byte, traits_type::eof())) return traits_type::not_eof(byte);
        const auto value = static_cast<std::uint8_t>(byte);
        append(&value, 1);
        return byte;
    }
    std::streamsize xsputn(const char* data, std::streamsize size) override {
        if (size) append(reinterpret_cast<const std::uint8_t*>(data), static_cast<std::size_t>(size));
        return size;
    }
    const std::size_t limit_;
    std::vector<std::uint8_t> bytes_;
    std::ostream json_sink_;
};

// Validate lengths/nesting/unique sorted keys without allocating a DOM or trusting CBOR counts.
// Response envelopes may contain floats, but never tags, indefinite items or non-text keys.
class SnapshotShape {
public:
    explicit SnapshotShape(std::span<const std::byte> bytes) : left_(bytes) {
        item(0);
        if (!left_.empty()) invalid_snapshot();
    }

private:
    std::span<const std::byte> take(std::uint64_t count) {
        if (count > left_.size()) invalid_snapshot();
        const auto result = left_.first(static_cast<std::size_t>(count));
        left_ = left_.subspan(result.size());
        return result;
    }

    unsigned byte() { return std::to_integer<unsigned>(take(1).front()); }

    std::uint64_t length(unsigned code) {
        if (code < 24) return code;
        if (code > 27) invalid_snapshot();
        std::uint64_t count = 0;
        for (const auto next : take(1U << (code - 24))) count = (count << 8) | std::to_integer<unsigned>(next);
        return count;
    }

    void item(unsigned depth) {
        if (depth > 64) invalid_snapshot();
        const unsigned initial = byte();
        const unsigned major = initial >> 5;
        const unsigned arg = initial & 31U;
        if (major == 7) {
            if (arg == 20 || arg == 21 || arg == 22) return;
            if (arg < 25 || arg > 27) invalid_snapshot();
            (void)length(arg);
            return;
        }
        if (major == 6) invalid_snapshot();
        const auto count = length(arg);
        if (major <= 1) return;
        if (major <= 3) { (void)take(count); return; }
        if (count > left_.size() / (major == 5 ? 2 : 1)) invalid_snapshot();
        std::string_view previous;
        for (std::uint64_t i = 0; i < count; ++i) {
            if (major == 5) {
                const auto key = byte();
                if (key >> 5 != 3) invalid_snapshot();
                const auto data = take(length(key & 31U));
                const std::string_view text(reinterpret_cast<const char*>(data.data()), data.size());
                if (i && text <= previous) invalid_snapshot();
                previous = text;
            }
            item(depth + 1);
        }
    }

    std::span<const std::byte> left_;
};

void write_boundary(SnapshotOutput& out, const std::optional<CacheBoundary>& boundary) {
    if (!boundary) { out.null(); return; }
    out.map(3);
    out.text("evidence"); out.integer(static_cast<unsigned>(boundary->evidence));
    out.text("kind"); out.integer(static_cast<unsigned>(boundary->kind));
    out.text("ttl"); out.integer(static_cast<unsigned>(boundary->ttl));
}

std::optional<CacheBoundary> boundary_from_json(const Json& value) {
    if (value.is_null()) return std::nullopt;
    if (!checkpoint_keys(value, {"kind", "evidence", "ttl"})) invalid_snapshot();
    return CacheBoundary{
        .kind = static_cast<PromptCacheMarkerKind>(
            number(value.at("kind"), static_cast<unsigned>(PromptCacheMarkerKind::PrivateLongAnchor))),
        .evidence = static_cast<SharedCandidateEvidence>(number(value.at("evidence"),
            static_cast<unsigned>(SharedCandidateEvidence::ExplicitBoundary) |
            static_cast<unsigned>(SharedCandidateEvidence::RequestedAutomatic) |
            static_cast<unsigned>(SharedCandidateEvidence::DefaultAutomatic) |
            static_cast<unsigned>(SharedCandidateEvidence::EngineStructural))),
        .ttl = static_cast<CacheBoundary::Ttl>(
            number(value.at("ttl"), static_cast<unsigned>(CacheBoundary::Ttl::OneHour)))};
}

std::string_view tool_name(ToolKind kind) {
    switch (kind) {
    case ToolKind::Function: return "function";
    case ToolKind::Custom: return "custom";
    }
    invalid_snapshot();
}

ToolKind tool_kind(const Json& value) {
    if (value == "function") return ToolKind::Function;
    if (value == "custom") return ToolKind::Custom;
    invalid_snapshot();
}

void write_turn(SnapshotOutput& out, const ChatTurn& turn) {
    out.map(11);
    out.text("cache_boundary_after"); write_boundary(out, turn.cache_boundary_after);
    out.text("content"); out.array(turn.content.size());
    for (const auto& part : turn.content) {
        out.map(6);
        out.text("cache_boundary_after"); write_boundary(out, part.cache_boundary_after);
        out.text("image_resize_policy"); out.integer(static_cast<unsigned>(part.image_resize_policy));
        out.text("kind"); out.integer(static_cast<unsigned>(part.kind));
        out.text("source");
        if (part.kind == ContentKind::Text) out.null();
        else {
            if (part.source.kind != SourceKind::Bytes || part.source.bytes.empty()) invalid_snapshot();
            out.map(2);
            out.text("bytes"); out.binary(part.source.bytes);
            out.text("media_type"); out.text(part.source.media_type);
        }
        out.text("text"); out.text(part.text);
        out.text("type_raw"); out.text(part.type_raw);
    }
    out.text("content_boundaries"); out.array(turn.content_boundaries.size());
    for (const auto& boundary : turn.content_boundaries) {
        if (boundary.parts > turn.content.size() || boundary.tool_calls > turn.tool_calls.size() ||
            boundary.reasoning_bytes > turn.reasoning_content.size()) invalid_snapshot();
        out.map(4);
        out.text("cache_boundary_after"); write_boundary(out, boundary.cache_boundary_after);
        out.text("parts"); out.integer(boundary.parts);
        out.text("reasoning_bytes"); out.integer(boundary.reasoning_bytes);
        out.text("tool_calls"); out.integer(boundary.tool_calls);
    }
    out.text("private_cache_boundary_after"); out.flag(turn.private_cache_boundary_after);
    out.text("reasoning_content"); out.text(turn.reasoning_content);
    out.text("role"); out.integer(static_cast<unsigned>(turn.role));
    out.text("tool_call_id"); out.text(turn.tool_call_id);
    out.text("tool_calls"); out.array(turn.tool_calls.size());
    for (const auto& call : turn.tool_calls) {
        out.map(4);
        out.text("arguments_json"); out.text(call.arguments_json);
        out.text("id"); out.text(call.id);
        out.text("kind"); out.text(tool_name(call.kind));
        out.text("name"); out.text(call.name);
    }
    out.text("tool_kind"); out.text(tool_name(turn.tool_kind));
    out.text("tool_result_is_error"); out.flag(turn.tool_result_is_error);
    out.text("tool_result_name");
    if (turn.tool_result_name) out.text(*turn.tool_result_name);
    else out.null();
}

std::string take_string(Json& value) { return std::move(value.get_ref<std::string&>()); }

std::optional<std::string> take_optional_string(Json& value) {
    if (value.is_null()) return std::nullopt;
    return take_string(value);
}

ChatTurn turn_from_json(Json& value) {
    if (!checkpoint_keys(value, {"role", "content", "tool_calls", "tool_call_id", "tool_kind",
            "tool_result_name", "tool_result_is_error", "reasoning_content", "cache_boundary_after",
            "private_cache_boundary_after", "content_boundaries"}) ||
        !value.at("content").is_array() || !value.at("tool_calls").is_array() ||
        !value.at("content_boundaries").is_array()) invalid_snapshot();
    ChatTurn turn{
        .role = static_cast<ChatRole>(number(value.at("role"), static_cast<unsigned>(ChatRole::Tool)))};
    turn.tool_call_id = take_string(value.at("tool_call_id"));
    turn.tool_kind = tool_kind(value.at("tool_kind"));
    turn.tool_result_name = take_optional_string(value.at("tool_result_name"));
    turn.tool_result_is_error = value.at("tool_result_is_error").get<bool>();
    turn.reasoning_content = take_string(value.at("reasoning_content"));
    turn.cache_boundary_after = boundary_from_json(value.at("cache_boundary_after"));
    turn.private_cache_boundary_after = value.at("private_cache_boundary_after").get<bool>();
    turn.content.reserve(value.at("content").size());
    for (auto& encoded : value.at("content")) {
        if (!checkpoint_keys(encoded, {"kind", "text", "type_raw", "source", "image_resize_policy",
                                       "cache_boundary_after"})) invalid_snapshot();
        ContentPart part{
            .kind = static_cast<ContentKind>(
                number(encoded.at("kind"), static_cast<unsigned>(ContentKind::Video))),
            .text = take_string(encoded.at("text")), .type_raw = take_string(encoded.at("type_raw")),
            .image_resize_policy = static_cast<ImageResizePolicy>(number(encoded.at("image_resize_policy"),
                static_cast<unsigned>(ImageResizePolicy::RejectOversized))),
            .cache_boundary_after = boundary_from_json(encoded.at("cache_boundary_after"))};
        auto& source = encoded.at("source");
        if (part.kind == ContentKind::Text) {
            if (!source.is_null()) invalid_snapshot();
        } else {
            if (!checkpoint_keys(source, {"bytes", "media_type"})) invalid_snapshot();
            auto& payload = source.at("bytes").get_binary();
            if (payload.empty()) invalid_snapshot();
            part.source.kind = SourceKind::Bytes;
            part.source.bytes = std::move(payload);
            part.source.media_type = take_string(source.at("media_type"));
        }
        turn.content.push_back(std::move(part));
    }
    turn.tool_calls.reserve(value.at("tool_calls").size());
    for (auto& call : value.at("tool_calls")) {
        if (!checkpoint_keys(call, {"id", "name", "arguments_json", "kind"})) invalid_snapshot();
        turn.tool_calls.push_back(ToolCall{.id = take_string(call.at("id")),
            .name = take_string(call.at("name")), .arguments_json = take_string(call.at("arguments_json")),
            .kind = tool_kind(call.at("kind"))});
    }
    for (const auto& group : value.at("content_boundaries")) {
        if (!checkpoint_keys(group, {"parts", "tool_calls", "reasoning_bytes", "cache_boundary_after"}))
            invalid_snapshot();
        turn.content_boundaries.push_back({
            .parts = static_cast<std::size_t>(number(group.at("parts"), turn.content.size())),
            .tool_calls = static_cast<std::size_t>(number(group.at("tool_calls"), turn.tool_calls.size())),
            .reasoning_bytes = static_cast<std::size_t>(number(group.at("reasoning_bytes"), turn.reasoning_content.size())),
            .cache_boundary_after = boundary_from_json(group.at("cache_boundary_after"))});
    }
    return turn;
}

void check_records(const OpenAIResponseStoreSnapshot& snapshot, ResponseSnapshotLimits limits) {
    if (!checkpoint_digest(snapshot.client_session_sha256) || !checkpoint_response_id(snapshot.latest_response_id) ||
        snapshot.records.empty() || snapshot.records.back().id != snapshot.latest_response_id)
        invalid_snapshot();
    if (snapshot.records.size() > limits.records)
        throw CheckpointFailure(Reason::MetadataLimit, "too many Responses checkpoint records");
    std::unordered_map<std::string_view, std::uint64_t> orders;
    orders.reserve(snapshot.records.size());
    std::uint64_t previous = 0;
    for (const auto& record : snapshot.records) {
        if (!checkpoint_response_id(record.id) || !record.client_session_sha256 ||
            *record.client_session_sha256 != snapshot.client_session_sha256 ||
            !checkpoint_response_id(record.session_key) || record.publication_order <= previous ||
            !record.response.is_object() || !orders.emplace(record.id, record.publication_order).second)
            invalid_snapshot();
        previous = record.publication_order;
    }
    for (const auto& record : snapshot.records) {
        if (!record.previous_response_id) continue;
        if (!checkpoint_response_id(*record.previous_response_id)) invalid_snapshot();
        const auto parent = orders.find(*record.previous_response_id);
        // A public ID may be deleted while its context remains in the DAG.
        if (parent != orders.end() && parent->second >= record.publication_order) invalid_snapshot();
    }
}

} // namespace

std::vector<std::uint8_t> encode_response_store_snapshot(const OpenAIResponseStoreSnapshot& snapshot,
                                                          ResponseSnapshotLimits limits) {
    check_records(snapshot, limits);
    std::unordered_map<const OpenAIResponseContextNode*, std::size_t> ids;
    std::vector<const OpenAIResponseContextNode*> lineage, contexts;
    std::size_t turns = 0;
    for (const auto& record : snapshot.records) {
        for (auto* node = record.context.get(); node && !ids.contains(node); node = node->parent.get()) {
            if (lineage.size() == limits.contexts - contexts.size())
                throw CheckpointFailure(Reason::MetadataLimit, "too many Responses checkpoint contexts");
            lineage.push_back(node);
        }
        while (!lineage.empty()) {
            const auto* node = lineage.back();
            lineage.pop_back();
            if (node->turns.size() > limits.turns - turns)
                throw CheckpointFailure(Reason::MetadataLimit, "too many Responses checkpoint turns");
            turns += node->turns.size();
            contexts.push_back(node);
            ids.emplace(node, contexts.size());
        }
    }
    SnapshotOutput out(limits.bytes);
    out.map(snapshot.replay_only ? 6 : 5);
    out.text("client_session_sha256"); out.text(snapshot.client_session_sha256);
    out.text("contexts"); out.array(contexts.size());
    std::size_t id = 0;
    for (const auto* node : contexts) {
        out.map(3);
        out.text("id"); out.integer(++id);
        out.text("parent"); out.integer(node->parent ? ids.at(node->parent.get()) : 0);
        out.text("turns"); out.array(node->turns.size());
        for (const auto& turn : node->turns) write_turn(out, turn);
    }
    out.text("latest_response_id"); out.text(snapshot.latest_response_id);
    out.text("records"); out.array(snapshot.records.size());
    for (const auto& record : snapshot.records) {
        out.map(9);
        out.text("client_session_sha256"); out.text(*record.client_session_sha256);
        out.text("context"); out.integer(record.context ? ids.at(record.context.get()) : 0);
        out.text("id"); out.text(record.id);
        out.text("input_items"); out.array(record.input_items.size());
        for (const auto& item : record.input_items) out.json(item);
        out.text("preserve_thinking");
        if (record.preserve_thinking) out.flag(*record.preserve_thinking);
        else out.null();
        out.text("previous_response_id");
        if (record.previous_response_id) out.text(*record.previous_response_id);
        else out.null();
        out.text("publication_order"); out.integer(record.publication_order);
        out.text("response"); out.json(record.response);
        out.text("session_key"); out.text(record.session_key);
    }
    if (snapshot.replay_only) { out.text("replay_only"); out.flag(true); }
    out.text("schema_version"); out.integer(runtime::kDurableSessionSchemaVersion);
    auto encoded = std::move(out).finish();
    (void)SnapshotShape(std::as_bytes(std::span(encoded)));
    return encoded;
}

OpenAIResponseStoreSnapshot decode_response_store_snapshot(std::span<const std::byte> bytes,
                                                           ResponseSnapshotLimits limits) {
    if (bytes.size() > limits.bytes)
        throw CheckpointFailure(Reason::StagingLimit, "Responses checkpoint exceeds staging budget");
    (void)SnapshotShape(bytes);
    try {
        const auto* data = reinterpret_cast<const std::uint8_t*>(bytes.data());
        auto root = Json::from_cbor(data, data + bytes.size());
        const bool replay = root.contains("replay_only");
        if (!(replay
                ? checkpoint_keys(root, {"schema_version", "client_session_sha256", "latest_response_id",
                                        "contexts", "records", "replay_only"})
                : checkpoint_keys(root, {"schema_version", "client_session_sha256", "latest_response_id",
                                        "contexts", "records"})) ||
            number(root.at("schema_version")) != runtime::kDurableSessionSchemaVersion ||
            (replay && root.at("replay_only") != true) || !root.at("contexts").is_array() ||
            !root.at("records").is_array()) invalid_snapshot();
        auto& raw_contexts = root.at("contexts");
        auto& raw_records = root.at("records");
        if (raw_contexts.size() > limits.contexts || raw_records.size() > limits.records)
            throw CheckpointFailure(Reason::MetadataLimit, "Responses checkpoint table exceeds budget");
        std::vector<OpenAIResponseContext> contexts(raw_contexts.size() + 1);
        std::vector<std::size_t> parents(contexts.size());
        std::vector<bool> used(contexts.size());
        std::size_t id = 0, turns = 0;
        for (auto& encoded : raw_contexts) {
            ++id;
            if (!checkpoint_keys(encoded, {"id", "parent", "turns"}) || number(encoded.at("id")) != id ||
                !encoded.at("turns").is_array()) invalid_snapshot();
            const auto parent = static_cast<std::size_t>(number(encoded.at("parent"), id - 1));
            auto& history = encoded.at("turns");
            if (history.size() > limits.turns - turns)
                throw CheckpointFailure(Reason::MetadataLimit, "too many Responses checkpoint turns");
            turns += history.size();
            std::vector<ChatTurn> decoded;
            decoded.reserve(history.size());
            for (auto& turn : history) decoded.push_back(turn_from_json(turn));
            parents[id] = parent;
            contexts[id] = append_openai_response_context(contexts[parent], std::move(decoded));
        }
        OpenAIResponseStoreSnapshot snapshot{
            .client_session_sha256 = take_string(root.at("client_session_sha256")),
            .latest_response_id = take_string(root.at("latest_response_id")), .replay_only = replay};
        snapshot.records.reserve(raw_records.size());
        for (auto& record : raw_records) {
            if (!checkpoint_keys(record, {"id", "session_key", "client_session_sha256", "previous_response_id",
                    "response", "input_items", "context", "publication_order", "preserve_thinking"}))
                invalid_snapshot();
            const auto context = static_cast<std::size_t>(number(record.at("context"), id));
            used[context] = true;
            auto& preserve = record.at("preserve_thinking");
            snapshot.records.push_back({
                .id = take_string(record.at("id")), .session_key = take_string(record.at("session_key")),
                .response = std::move(record.at("response")),
                .input_items = std::move(record.at("input_items").get_ref<Json::array_t&>()),
                .context = contexts[context],
                .preserve_thinking = preserve.is_null() ? std::nullopt : std::optional(preserve.get<bool>()),
                .client_session_sha256 = take_string(record.at("client_session_sha256")),
                .previous_response_id = take_optional_string(record.at("previous_response_id")),
                .publication_order = number(record.at("publication_order"))});
        }
        for (; id > 0; --id) {
            if (!used[id]) invalid_snapshot();
            used[parents[id]] = true;
        }
        check_records(snapshot, limits);
        return snapshot;
    } catch (const Json::exception&) { invalid_snapshot(); }
}

} // namespace ninfer::serve
