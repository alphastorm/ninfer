#pragma once

#include "runtime/contract/continuation_checkpoint.h"

#include <atomic>
#include <functional>
#include <utility>

namespace ninfer { class Engine; class PreparedPrompt; class GenerationHandle; }
namespace ninfer::models { enum class Architecture; }

namespace ninfer::runtime {

enum class DurableExportState : std::uint8_t { Exported, Refused, Stale };
enum class DurableImportState : std::uint8_t {
    Imported, CapacityRefused, Corrupt, IdentityMismatch, PolicyDisabled, Unavailable
};
enum class DurablePrepareState : std::uint8_t {
    Prepared, CapacityRefused, Corrupt, IdentityMismatch, PolicyDisabled, Unavailable
};
enum class DurableSaveIntent : std::uint8_t { Automatic, Explicit, Final, Survivor };
enum class DurableHostShortage : std::uint8_t { None, Busy, NoHostArena, HostCapacity, HostContiguity };

struct DurableSessionEpoch {
    std::uint64_t value = 0;
    // Retains the Engine publication gate, never serialization authority by itself.
    std::shared_ptr<const void> gate;
};

struct DurableExportReclaim {
    bool considered = false;
    std::uint64_t prepare_attempts = 0;
    std::uint64_t reclaimed_owners = 0;
    std::uint64_t reclaim_declined = 0;
    std::uint64_t reclaimed_cache_steps = 0;
    std::uint64_t reclaimed_host_bytes = 0;
    DurableHostShortage host_shortage = DurableHostShortage::None;
};

struct DurableExportResult {
    DurableExportState state = DurableExportState::Refused;
    DurableReason reason = DurableReason::IoUnavailable;
    DurableCheckpointStats stats;
    DurableSessionEpoch captured_epoch;
    DurableExportReclaim reclaim;
    // Store retains these through both quota passes, even when publication fails.
    std::vector<std::shared_ptr<const ContinuationCheckpointReader>> proof_pins;
    // This export contributed exactly one lease retirement to checkpoint_progress().
    bool returned_lease = false;
};

struct DurablePublicationResult {
    DurableExportState state = DurableExportState::Refused;
    DurableReason reason = DurableReason::IoUnavailable;
};

struct DurableImportResult {
    DurableImportState state = DurableImportState::Unavailable;
    DurableReason reason = DurableReason::IoUnavailable;
    DurableCheckpointStats stats;
};

struct DurableImportTarget {
    std::string session_sha256;
    std::string expected_tag;
    DurableSessionEpoch expected_epoch;
    std::optional<std::string> shared_reuse_scope;
    bool allow_prefix_reuse = false;
    bool cache_participation = false;
};

// Unique ownership. Destruction aborts and retires outstanding consumers. Commit may run
// under the Responses lock; after publishing native handles it cannot fail or call Responses.
class DurableEngineImport {
public:
    virtual ~DurableEngineImport() = default;
    [[nodiscard]] virtual DurableImportResult commit() noexcept = 0;
    virtual void abort() noexcept = 0;
};

struct DurablePrepareResult {
    DurablePrepareState state = DurablePrepareState::Unavailable;
    DurableReason reason = DurableReason::IoUnavailable;
    std::unique_ptr<DurableEngineImport> prepared;
};

// Abandoned is a terminal pressure-only loss after the provider recorded exhaustion
// of its retry budget/window and rechecked the same publication. It is never coverage.
enum class PressureCheckpointOutcome : std::uint8_t { Pending, Settled, Abandoned };
// A live native turn owns the witness, including across in-place adoption.
// A consultation names one order of that turn; a verifier job is not a pin.
// Without this witness the consultation is save/proof-only, never authority for loss.
struct PressureEndpoint {
    std::uint64_t publication_order;
    std::weak_ptr<const std::atomic<std::uint64_t>> lifetime;
    bool save_only = false;

    bool current() const noexcept {
        const auto live = lifetime.lock();
        return live && live->load() == publication_order;
    }
};
struct PressureCheckpointVictim {
    std::string_view session_sha256;
    std::string_view checkpoint_tag;
    PressureCheckpointOutcome outcome = PressureCheckpointOutcome::Pending;
    DurableReason reason = DurableReason::None;
    std::optional<PressureEndpoint> endpoint;
};

class PressureCheckpointHandler {
public:
    virtual ~PressureCheckpointHandler() = default;
    // Nonblocking epoch of facts that can supersede a terminal refusal, including
    // full -> reusable producer capacity and newly confirmed proof, not ordinary completions.
    [[nodiscard]] virtual std::optional<std::uint64_t> terminal_revision() const noexcept { return {}; }
    // Worker-only consumption check for Abandoned; no I/O, allocation or lock wait.
    [[nodiscard]] virtual bool allows_pressure_loss() const noexcept = 0;
    virtual void save_before_eviction(std::span<PressureCheckpointVictim>) noexcept = 0;
    // Pending promises replacement work for this name or a registered wake source.
    // Settled means no producer; neither result permits loss.
    virtual PressureCheckpointOutcome invalidate_saved(std::string_view session, std::string_view tag) noexcept = 0;
};

class CurrentGenerationGuard {
public:
    using Release = void (*)(const void*) noexcept;
    CurrentGenerationGuard() noexcept = default;
    CurrentGenerationGuard(std::shared_ptr<const void> owner, Release release) noexcept
        : owner_(std::move(owner)), release_(release) {}
    CurrentGenerationGuard(const CurrentGenerationGuard&) = delete;
    CurrentGenerationGuard& operator=(const CurrentGenerationGuard&) = delete;
    CurrentGenerationGuard(CurrentGenerationGuard&& other) noexcept
        : owner_(std::move(other.owner_)), release_(other.release_) {}
    CurrentGenerationGuard& operator=(CurrentGenerationGuard&& other) noexcept {
        if (this != &other) {
            reset();
            owner_ = std::move(other.owner_);
            release_ = other.release_;
        }
        return *this;
    }
    ~CurrentGenerationGuard() { reset(); }
    [[nodiscard]] explicit operator bool() const noexcept { return static_cast<bool>(owner_); }

private:
    void reset() noexcept {
        if (owner_) release_(owner_.get());
        owner_.reset();
    }
    std::shared_ptr<const void> owner_;
    Release release_ = nullptr;
};

// Available at a single proof boundary is not eviction authority. All stages
// and the worker's final current-generation guard must succeed.
enum class ProofStatus { Available, Transient, Rejected };
constexpr ProofStatus failed_proof(DurableReason reason) noexcept {
    return reason == DurableReason::IoUnavailable || reason == DurableReason::Capacity ||
           reason == DurableReason::TransactionBusy ? ProofStatus::Transient : ProofStatus::Rejected;
}

class ReclaimableSessionProof {
public:
    virtual ~ReclaimableSessionProof() = default;
    [[nodiscard]] virtual std::shared_ptr<const ContinuationCheckpointReader> reader() const noexcept = 0;
    [[nodiscard]] virtual const DurableCheckpointStats& expected_stats() const noexcept = 0;
    [[nodiscard]] virtual const DurableLimits& limits() const noexcept = 0;
    [[nodiscard]] virtual const RuntimeFingerprintV2& fingerprint() const noexcept = 0;
    // Off-worker after all native bytes and geometry were validated; checks the live pointer
    // and the pinned, delivered index identity. Nothing may consult mutable Session here.
    [[nodiscard]] virtual ProofStatus attest() noexcept = 0;
    // The worker takes all plan guards in digest order and retains them through release.
    // No disk, mutex wait, allocation, or proof from a merely pinned generation.
    [[nodiscard]] virtual CurrentGenerationGuard try_guard_current() const noexcept = 0;
};

struct ProofLookup {
    ProofStatus status = ProofStatus::Rejected;
    std::unique_ptr<ReclaimableSessionProof> proof;
};

class ReclaimableSessionOracle {
public:
    virtual ~ReclaimableSessionOracle() = default;
    [[nodiscard]] virtual ProofLookup
    pin_recoverable(std::string_view session, std::string_view tag) const noexcept = 0;
};

// Local generation engines only. Serving never owns a Session or rank resource.
class CheckpointEngineAccess {
public:
    [[nodiscard]] static models::Architecture loaded_architecture(const Engine&);
    [[nodiscard]] static DurableNativeLayout checkpoint_layout(const Engine&);
    [[nodiscard]] static DurableFrontendIdentity frontend_identity(const Engine&);
    [[nodiscard]] static DurableEngineIdentity engine_identity(const Engine&);
    [[nodiscard]] static DurableSessionEpoch session_epoch(Engine&, std::string_view session);
    [[nodiscard]] static std::uint64_t publication_order(const GenerationHandle&);
    static void set_checkpoint_tag(PreparedPrompt&, std::string_view tag);
    static void response_stored(Engine&, std::string_view session, std::string_view tag) noexcept;
    static void response_abandoned(Engine&, std::string_view session, std::string_view tag) noexcept;
    // Retire only the exact acknowledged name; leave ordinary cache ownership intact.
    static void response_deleted(Engine&, std::string_view session, std::string_view tag);

    // Convert transfer exceptions to a refusal retaining the actual reclaim work done.
    // Exported alone does not acknowledge publication.
    [[nodiscard]] static DurableExportResult export_session(
        Engine&, std::string_view session, std::string_view expected_tag,
        ContinuationCheckpointWriter&, const DurableLimits&, DurableSaveIntent) noexcept;
    [[nodiscard]] static DurablePublicationResult publish_export(
        Engine&, std::string_view session, std::string_view tag,
        DurableSessionEpoch, const std::function<bool()>& replace_sync);
    [[nodiscard]] static DurablePrepareResult prepare_import(
        Engine&, const DurableImportTarget&, const ContinuationCheckpointReader&,
        const RuntimeFingerprintV2&, const DurableCheckpointStats&, const DurableLimits&);

    static void set_pressure_checkpoint_handler(Engine&, std::shared_ptr<PressureCheckpointHandler>);
    static void set_reclaimable_session_oracle(Engine&, std::shared_ptr<const ReclaimableSessionOracle>);
    [[nodiscard]] static std::uint64_t checkpoint_progress(const Engine&) noexcept;
    static void notify_checkpoint_progress(Engine&) noexcept;
private:
    static void settle_response(Engine&, std::string_view, std::string_view, bool) noexcept;
    static void initialize_pressure(Engine&);
};

} // namespace ninfer::runtime
