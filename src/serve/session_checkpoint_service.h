#pragma once

#include "serve/automatic_checkpoint_queue.h"
#include "serve/session_checkpoint_store.h"

#include <atomic>

namespace ninfer::serve {

enum class CheckpointResponsePublication { Absent, Publishing, Stored };

// A live scoped Responses-store revision and publication guard, not a second store.
// The owner prebuilds the replacement, rechecks the guards and commits native under its
// mutex, then swaps the DAG without allocation. Null native is authenticated replay-only.
class CheckpointResponsesRestore {
public:
    virtual ~CheckpointResponsesRestore() = default;
    [[nodiscard]] virtual runtime::DurableImportResult
    commit(OpenAIResponseStoreSnapshot, runtime::DurableEngineImport* native) = 0;
};

struct CheckpointDeletePreparation {
    bool found = false;
    runtime::DurableReason reason = runtime::DurableReason::None;
    std::optional<OpenAIResponseStoreSnapshot> survivors;
};

class CheckpointResponsesDelete {
public:
    virtual ~CheckpointResponsesDelete() = default;
    // Merge RAM and authenticated disk lineage, prebuild the complete mutation and
    // release the Responses mutex before returning. No mutation is yet visible.
    [[nodiscard]] virtual CheckpointDeletePreparation prepare(const OpenAIResponseStoreSnapshot* disk) = 0;
    // Recheck revision/publication and call publish only for an admissible mutation.
    // Erase/swap RAM only after success; failed publication must leave RAM unchanged.
    // Adopt the actual published replay marker, including a typed native-absence downgrade.
    [[nodiscard]] virtual runtime::DurablePublicationResult
    commit(bool replay_only, const std::function<runtime::DurablePublicationResult()>& publish) = 0;
};

struct SessionCheckpointBindings {
    std::function<runtime::DurableSessionEpoch(std::string_view)> session_epoch;
    std::function<runtime::DurableExportResult(std::string_view, std::string_view,
        runtime::ContinuationCheckpointWriter&, const runtime::DurableLimits&, runtime::DurableSaveIntent)> export_session;
    std::function<runtime::DurablePublicationResult(std::string_view, std::string_view,
        runtime::DurableSessionEpoch, const std::function<bool()>&)> publish_export;
    std::function<runtime::DurablePrepareResult(const runtime::DurableImportTarget&,
        const runtime::ContinuationCheckpointReader&, const runtime::RuntimeFingerprintV2&,
        const runtime::DurableCheckpointStats&, const runtime::DurableLimits&)> prepare_import;
    std::function<void(std::string_view, std::string_view)> response_stored;
    std::function<void(std::string_view, std::string_view)> response_deleted;
    std::function<std::uint64_t()> engine_progress;
    std::function<void()> notify_engine;

    std::function<std::optional<OpenAIResponseStoreSnapshot>(std::string_view)> snapshot;
    struct OrderedTag {
        std::string tag;
        std::uint64_t publication_order;
    };
    // Copy both fields from the same live response, in Engine publication order.
    std::function<std::optional<OrderedTag>(std::string_view)> latest_tag;
    std::function<std::vector<std::string>()> session_digests;
    std::function<CheckpointResponsePublication(std::string_view, std::string_view)> publication;
    std::function<std::unique_ptr<CheckpointResponsesRestore>(std::string_view)> begin_restore;
    std::function<std::unique_ptr<CheckpointResponsesDelete>(std::string_view, std::string_view)> begin_delete;
};

struct SessionCheckpointServiceOptions {
    std::string principal_scope;
    std::filesystem::path shutdown_report;
    std::string shutdown_launch_id;
    std::uint32_t min_tokens = 0;
    bool autosave = true;
    bool pressure_save = true;
};

struct ShutdownCheckpointSummary {
    std::uint64_t saved = 0, skipped = 0, refused = 0;
    [[nodiscard]] bool complete() const noexcept { return refused == 0; }
};

// No concrete Engine/HTTP wiring here. The final integration must supply every binding
// from the real Engine and existing scoped Responses store before registering the service.
class SessionCheckpointService final : public runtime::PressureCheckpointHandler,
                                       public runtime::ReclaimableSessionOracle {
public:
    // For a pressure loss, true acknowledges durable delivery; an uncertain write is false.
    using Receipt = std::function<bool(const nlohmann::json&)>;
    SessionCheckpointService(SessionCheckpointStore, SessionCheckpointBindings,
                             SessionCheckpointServiceOptions, Receipt,
                             AutomaticCheckpointQueue::Now = AutomaticCheckpointQueue::Clock::now);
    ~SessionCheckpointService() override;
    void observe_responses(OpenAIResponsesStore&);
    // Retained verifier references may outlive the attachment and its Engine.
    void detach() noexcept;

    [[nodiscard]] runtime::DurableImportResult restore(
        std::string_view session, std::optional<std::string_view> required_response,
        std::optional<std::string> principal_scope, bool allow_prefix_reuse, bool cache_participation);
    [[nodiscard]] nlohmann::json save(std::string_view session);
    [[nodiscard]] nlohmann::json status(std::string_view session) const;
    [[nodiscard]] SessionCheckpointEraseResult erase(std::string_view session);
    [[nodiscard]] SessionCheckpointEraseResult erase_response(std::string_view session, std::string_view id);
    void response_stored(std::string_view session, std::string_view tag, std::uint32_t frontier_tokens) noexcept;
    void publication_changed() noexcept;
    void storage_changed() noexcept;
    void engine_progress_changed() noexcept;
    void request_stop() noexcept { automatic_.request_stop(); }
    [[nodiscard]] bool stopping() const noexcept { return automatic_.stopping(); }
    [[nodiscard]] auto guard_response_insert() const { return automatic_.guard_response_insert(); }
    [[nodiscard]] bool final_save() noexcept;

    [[nodiscard]] std::optional<std::uint64_t> terminal_revision() const noexcept override {
        return store_.terminal().revision();
    }
    [[nodiscard]] bool allows_pressure_loss() const noexcept override { return automatic_.allows_pressure_loss(); }
    void save_before_eviction(std::span<runtime::PressureCheckpointVictim>) noexcept override;
    runtime::PressureCheckpointOutcome invalidate_saved(std::string_view session, std::string_view tag) noexcept override;
    [[nodiscard]] runtime::ProofLookup
    pin_recoverable(std::string_view session, std::string_view tag) const noexcept override;

private:
    struct Save {
        SessionCheckpointSaveResult result;
        std::string tag;
        bool covered = false, replay_only = false;
        bool returned_lease = false;
    };
    [[nodiscard]] Save save_session(std::string_view, std::optional<std::string_view>,
                                    runtime::DurableSaveIntent, bool allow_covered);
    [[nodiscard]] AutomaticCheckpointResult automatic_save(std::string_view, std::optional<std::string_view>);
    [[nodiscard]] std::shared_ptr<std::mutex> session_operation(std::string_view);
    [[nodiscard]] nlohmann::json save_receipt(const Save&) const;
    void receipt(const nlohmann::json&) const noexcept;
    bool pressure_abandoned(const PressureAbandonment&) const;
    bool write_shutdown_report(const ShutdownCheckpointSummary&) const noexcept;

    const SessionCheckpointStore store_;
    const SessionCheckpointBindings bindings_;
    const SessionCheckpointServiceOptions options_;
    const Receipt emit_;
    std::mutex operations_mutex_, final_mutex_;
    std::once_flag detached_;
    std::unordered_map<std::string, std::weak_ptr<std::mutex>> operations_;
    std::optional<bool> final_result_;
    AutomaticCheckpointQueue automatic_;
};

} // namespace ninfer::serve
