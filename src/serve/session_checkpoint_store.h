#pragma once

#include "runtime/contract/checkpoint_io.h"
#include "runtime/contract/durable_engine_api.h"
#include "serve/checkpoint_identity.h"
#include "serve/checkpoint_policy.h"
#include "serve/session_checkpoint_snapshot.h"

#include <filesystem>

namespace ninfer::serve {

struct SessionCheckpointStoreOptions {
    std::filesystem::path root;
    std::uint64_t quota_bytes = 64ULL << 30;
    std::uint32_t short_session_tokens = 0;
    runtime::DurableLimits limits;
    std::size_t max_response_records = 65'536;
    std::optional<crypto::Sha256Digest> origin_key;
    bool require_origin_auth = true;
};

class CheckpointGeneration;

// A default token expects a missing current. A loaded token pins the exact generation.
class SessionCheckpointVersion {
    friend class SessionCheckpointStore;
    std::shared_ptr<CheckpointGeneration> generation_;
};

struct SessionCheckpointSaveResult {
    runtime::DurableExportState state = runtime::DurableExportState::Refused;
    runtime::DurableReason reason = runtime::DurableReason::IoUnavailable;
    runtime::DurableCheckpointStats engine;
    runtime::DurableExportReclaim reclaim;
    std::string generation;
    bool pinned_quota = false;
    [[nodiscard]] bool committed() const noexcept {
        return state == runtime::DurableExportState::Exported && reason == runtime::DurableReason::None;
    }
};

struct VerifiedSessionCheckpoint {
    OpenAIResponseStoreSnapshot responses;
    std::shared_ptr<const runtime::ContinuationCheckpointReader> engine;
    runtime::DurableCheckpointStats expected_engine;
    SessionCheckpointVersion version;
    std::string generation;
    std::uint64_t created_at_unix_ms = 0;
    std::uint64_t bytes = 0;
    bool origin_authenticated = false;
};

enum class SessionCheckpointLoadState : std::uint8_t { Available, Missing, Incompatible, Corrupt, Unavailable };
struct SessionCheckpointLoadResult {
    SessionCheckpointLoadState state = SessionCheckpointLoadState::Missing;
    runtime::DurableReason reason = runtime::DurableReason::NoSessionRecords;
    std::optional<VerifiedSessionCheckpoint> checkpoint;

    [[nodiscard]] runtime::DurableReason native_coverage(std::string_view tag) const noexcept {
        using Reason = runtime::DurableReason;
        if (!checkpoint) return state == SessionCheckpointLoadState::Missing ? Reason::RequiredResponseMissing : reason;
        if (!checkpoint->origin_authenticated) return Reason::OriginRequired;
        if (!checkpoint->engine || checkpoint->responses.latest_response_id != tag) return Reason::RequiredResponseMissing;
        return Reason::None;
    }
};

struct SessionCheckpointEraseResult {
    bool erased = false;
    runtime::DurableReason reason = runtime::DurableReason::None;
};

// Shared by the catalog and coordinator; readers may outlive the service.
// A terminal change is never just a counter update (or just a wake).
class CheckpointTerminalSignal : public CheckpointQueueSignal {
public:
    enum class Fact { Storage, Publication, Proof, Slot, Answer };
    using Wake = std::function<void()>;
    void listen(const Wake&);
    void disconnect() noexcept;
    void publish(Fact, std::uint64_t count = 1) noexcept;
    std::uint64_t revision() const noexcept { return revision_.load(); }
    std::uint64_t storage() const noexcept { return storage_.load(); }
    std::uint64_t publication() const noexcept { return publication_.load(); }
private:
    std::atomic<std::uint64_t> revision_{0}, storage_{0}, publication_{0};
    const Wake* listener_ = nullptr;
    unsigned notifying_ = 0;
};

class SessionCheckpointStore {
public:
    using ExportCheckpoint =
        std::function<runtime::DurableExportResult(runtime::ContinuationCheckpointWriter&)>;
    using PublishExport = std::function<runtime::DurablePublicationResult(
        runtime::DurableSessionEpoch, const std::function<bool()>& replace_sync)>;

    class Impl;
    // A null selection uses the native anchored io_uring backend. An unavailable
    // selection never falls back and cannot construct a writable production store.
    SessionCheckpointStore(SessionCheckpointStoreOptions, CheckpointIdentity,
                           std::shared_ptr<runtime::ContinuationCheckpointReadQueue> selection = {});

    [[nodiscard]] const CheckpointIdentity& identity() const noexcept;
    [[nodiscard]] const runtime::DurableLimits& limits() const noexcept;
    [[nodiscard]] CheckpointTerminalSignal& terminal() const noexcept;
    // Replay-only saves require no exporter but still require the caller's publication guard.
    // All staging/quoting is finished before publish; the callback replaces and syncs current.
    // An expected version is mandatory for DELETE and distinguishes prior absence from no check.
    [[nodiscard]] SessionCheckpointSaveResult save(
        const OpenAIResponseStoreSnapshot&, const ExportCheckpoint&, const PublishExport&,
        std::optional<SessionCheckpointVersion> expected = {}) const;
    [[nodiscard]] SessionCheckpointLoadResult load(
        std::string_view digest, std::optional<std::string_view> required_response = {}) const;
    // Exact native coverage of the latest tag. An authenticated manifest for another
    // tag, or a Responses-only one, refuses before any payload is opened.
    [[nodiscard]] SessionCheckpointLoadResult load_exact(std::string_view digest, std::string_view tag) const;
    [[nodiscard]] nlohmann::json status(std::string_view digest) const;
    [[nodiscard]] bool may_hold(std::string_view digest) const noexcept;
    [[nodiscard]] SessionCheckpointEraseResult erase(std::string_view digest,
                                                     const SessionCheckpointVersion&) const;
    void quarantine(const SessionCheckpointVersion&, runtime::DurableReason) const noexcept;
    [[nodiscard]] runtime::ProofLookup
    pin_recoverable(std::string_view digest, std::string_view tag) const noexcept;
    void collect_garbage() const;

private:
    SessionCheckpointLoadResult read_checkpoint(std::string_view, std::optional<std::string_view>, bool exact) const;
    std::shared_ptr<Impl> impl_;
};

} // namespace ninfer::serve
