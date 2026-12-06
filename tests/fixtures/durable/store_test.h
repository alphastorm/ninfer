#pragma once

#include "core/io/durable_file.h"
#include "fixtures/durable/posix_test.h"
#include "models/common/context/durable_layout.h"
#include "serve/session_checkpoint_store.h"

#include <unistd.h>
#include <atomic>

namespace durable_test {
namespace rt = ninfer::runtime;
namespace sv = ninfer::serve;
using Json = nlohmann::json;
using Reason = rt::DurableReason;
inline constexpr std::string_view bearer = "public-fixture-only-not-a-production-credential";
inline const std::string session(64, 'a');
inline const std::string foreign(64, 'b');
inline const std::string principal = "principal:" + std::string(64, 'c');

inline std::span<const std::byte> bytes(std::string_view value) {
    return std::as_bytes(std::span(value));
}

inline rt::DurableNativeLayout native_layout() {
    rt::DurableNativeLayout result{.continuation_codec = "qwen4-checkpoint-set/1", .state_bytes = 16, .state_alignment = 2,
        .state_fields = {{.role = "sample_hidden", .dtype = "bf16", .shape = {8, 1, 1, 1},
                          .layers = 1, .offset = 0, .layer_stride = 16, .bytes = 16, .alignment = 2}},
        .pools = {{.pool_id = 0, .name = "main", .storage_type = "bf16", .layers = 1,
            .tokens_per_page = 64, .kv_heads = 1, .head_dim = 2,
            .page_bytes = 512, .host_serialization_stride = 512, .alignment = 2,
            .planes = {{.role = "key", .dtype = "bf16", .leading_extent = 2, .head_extent = 1, .tokens_per_row = 1,
                        .offset = 0, .row_stride = 4, .head_stride = 256, .alignment = 2},
                       {.role = "value", .dtype = "bf16", .leading_extent = 2, .head_extent = 1, .tokens_per_row = 1,
                        .offset = 256, .row_stride = 4, .head_stride = 256, .alignment = 2}}}}};
    const auto layout = Json(result);
    auto native = layout.at("pools").front();
    native.erase("layout_sha256");
    result.pools.front().layout_sha256 = sv::checkpoint_sha256(bytes(native.dump()));
    const Json state{{"state_bytes", layout.at("state_bytes")}, {"state_alignment", layout.at("state_alignment")},
                     {"state_fields", layout.at("state_fields")}, {"draft_ring", layout.at("draft_ring")}};
    result.state_layout_sha256 = sv::checkpoint_sha256(bytes(state.dump()));
    return result;
}

inline sv::CheckpointIdentity identity(std::string linear_dtype = "bf16") {
    rt::RuntimeFingerprintV2 v;
    v.build = {std::string(40, 'a'), std::string(40, 'b'), false, "rtx5090", "Release",
               std::string(64, 'c'), "linux", "GNU 13", "NVIDIA 13", "13.1", "120a"};
    v.model = {std::string(64, 'd'), "qwen4", "q4-ninfer", std::string(64, 'f')};
    v.frontend = {std::string(64, '1'), std::string(64, '2'), std::string(64, '3'),
                  "disabled", "qwen4-parser/1", "qwen4-identity/1"};
    v.engine = {.max_context = 131072, .context_capacity_bytes = 1ULL << 30,
        .kv_dtype = "bf16", .linear_state_dtype = std::move(linear_dtype), .max_concurrency = 2,
        .prefill_chunk = 256, .speculative_backend = "none", .length_policy = "adaptive",
        .proposal_head = "full"};
    v.deployment.profile = "fixture";
    v.native_layout = native_layout();
    return sv::CheckpointIdentity(std::move(v));
}

inline sv::StoredOpenAIResponse record(std::string digest, std::string tag, std::uint64_t order = 1) {
    return {.id = tag, .session_key = "http:" + digest,
        .response = {{"object", "response"}, {"id", tag}, {"instructions", "retained"}},
        .input_items = {Json{{"type", "message"}, {"role", "user"}}},
        .client_session_sha256 = std::move(digest), .publication_order = order};
}

inline sv::OpenAIResponseStoreSnapshot snapshot(std::string digest = session, std::string tag = "resp-a") {
    auto value = record(digest, tag);
    return {std::move(digest), std::move(tag), {std::move(value)}};
}

// Test-only POSIX selector: all target offsets and bytes are read from the real pinned fd.
// Queue-facility proof is separate and never replaced with this selector in product startup.
class FileReadQueue final : public rt::ContinuationCheckpointReadQueue {
public:
    bool available() const noexcept override { return enabled.load(); }
    std::string_view backend_name() const noexcept override { return "test-pread"; }
    std::unique_ptr<rt::ContinuationCheckpointReadCompletion> submit(
        int fd, std::span<const rt::ContinuationCheckpointReadRequest> requests) override {
        struct Completion final : rt::ContinuationCheckpointReadCompletion {
            void wait() override { if (failure) std::rethrow_exception(failure); }
            std::exception_ptr failure;
        };
        auto result = std::make_unique<Completion>();
        try {
            if (fail_reads.load()) throw std::system_error(EIO, std::generic_category());
            for (const auto& request : requests) {
                const auto actual = ::pread(fd, request.destination.data(), request.destination.size(),
                                            static_cast<off_t>(request.file_offset));
                if (actual < 0 || static_cast<std::size_t>(actual) != request.destination.size())
                    throw std::system_error(actual < 0 ? errno : EIO, std::generic_category());
            }
        } catch (...) { result->failure = std::current_exception(); }
        return result;
    }
    std::atomic<bool> enabled{true}, fail_reads{false};
};

inline sv::SessionCheckpointStoreOptions store_options(const std::filesystem::path& dir) {
    return {.root = dir, .quota_bytes = 4U << 20U,
        .limits = {.staging_bytes = 64U << 10U, .write_buffer_bytes = 64U << 10U},
        .origin_key = sv::derive_checkpoint_origin_key(bearer)};
}

inline rt::DurablePublicationResult publish(rt::DurableSessionEpoch, const std::function<bool()>& sync) {
    if (!sync()) return {};
    return {rt::DurableExportState::Exported, Reason::None};
}

inline constexpr std::string_view index_bytes = "\xa1\x66" "format\x67" "fixture";
inline rt::DurableExportResult stream(rt::ContinuationCheckpointWriter& writer, std::string_view state = "immutable-state!") {
    if (!writer.write_file("engine/state/0.bin", 0, state.size(), bytes(state.substr(0, state.size() / 2)), 2) ||
        !writer.write_file("engine/state/0.bin", state.size() / 2, state.size(), bytes(state.substr(state.size() / 2)), 2) ||
        !writer.write_file("engine/index.cbor", 0, index_bytes.size(), bytes(index_bytes), 1) ||
        !writer.write_file("engine/kv/0.bin", 0, 0, {}, 2))
        return {.reason = Reason::IoUnavailable};
    return {.state = rt::DurableExportState::Exported, .reason = Reason::None,
        .stats = {.frontier_tokens = 65, .restored_tokens = 64,
                  .payload_bytes = index_bytes.size() + state.size(), .points = 1, .states = 1}};
}

inline sv::SessionCheckpointSaveResult save(const sv::SessionCheckpointStore& store,
    const sv::OpenAIResponseStoreSnapshot& snapshot, std::string_view state = "immutable-state!") {
    return store.save(snapshot, [&](auto& writer) { return stream(writer, state); }, publish);
}

inline std::filesystem::path generations(const std::filesystem::path& root, std::string_view digest = session) {
    return root / "sessions" / digest / "generations";
}

inline std::filesystem::path current(const std::filesystem::path& root, std::string_view digest = session) {
    return root / "sessions" / digest / "current";
}

inline std::vector<std::byte> deliver(const rt::ContinuationCheckpointReader& reader, std::string_view name) {
    const auto size = reader.file_size(name);
    check(size.has_value(), "payload descriptor unavailable");
    std::vector<std::byte> output(*size);
    check(reader.read_file(name, 0, output), "payload delivery failed");
    return output;
}

inline void validate(const rt::ContinuationCheckpointReader& reader, std::string_view expected = "immutable-state!") {
    check(std::ranges::equal(deliver(reader, "engine/index.cbor"), bytes(index_bytes)), "index bytes differ");
    check(std::ranges::equal(deliver(reader, "engine/state/0.bin"), bytes(expected)), "native state bytes differ");
    if (reader.file_size("engine/kv/0.bin")) (void)deliver(reader, "engine/kv/0.bin");
    check(reader.verify_complete(), "exact delivery not verified");
}

} // namespace durable_test
