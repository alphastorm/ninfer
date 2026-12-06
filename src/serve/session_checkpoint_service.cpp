#include "serve/session_checkpoint_service.h"

#include "core/io/durable_file.h"

#include <unistd.h>

namespace ninfer::serve {
namespace {

using Reason = runtime::DurableReason;
using Export = runtime::DurableExportState;
using Import = runtime::DurableImportState;
using Prepare = runtime::DurablePrepareState;
using Intent = runtime::DurableSaveIntent;
using Load = SessionCheckpointLoadState;
using Json = nlohmann::json;

SessionCheckpointBindings require_bindings(SessionCheckpointBindings b) {
    if (!b.session_epoch || !b.export_session || !b.publish_export || !b.prepare_import ||
        !b.response_stored || !b.engine_progress || !b.notify_engine || !b.snapshot || !b.latest_tag ||
        !b.session_digests || !b.publication || !b.begin_restore || !b.begin_delete)
        throw std::invalid_argument("incomplete checkpoint service bindings");
    return b;
}

Reason caught_reason() noexcept {
    try { throw; }
    catch (const CheckpointFailure& error) { return error.reason; }
    catch (const std::system_error& error) { return checkpoint_io_reason(error.code()); }
    catch (const std::bad_alloc&) { return Reason::Capacity; }
    catch (...) { return Reason::IoUnavailable; }
}

std::string_view import_name(Import state) {
    switch (state) {
    case Import::Imported: return "imported";
    case Import::CapacityRefused: return "capacity_refused";
    case Import::Corrupt: return "corrupt";
    case Import::IdentityMismatch: return "identity_mismatch";
    case Import::PolicyDisabled: return "policy_disabled";
    case Import::Unavailable: return "unavailable";
    }
    std::terminate();
}

Import import_state(Reason reason) {
    switch (reason) {
    case Reason::Capacity:
    case Reason::Quota:
    case Reason::StagingLimit:
    case Reason::MetadataLimit: return Import::CapacityRefused;
    case Reason::InvalidManifest:
    case Reason::InvalidIndex:
    case Reason::OriginMacMismatch:
    case Reason::PayloadSizeMismatch:
    case Reason::PayloadDigestMismatch: return Import::Corrupt;
    case Reason::OriginRequired:
    case Reason::CacheDisabled:
    case Reason::StoreDisabled: return Import::PolicyDisabled;
    case Reason::OriginKeyUnavailable:
    case Reason::Cancelled:
    case Reason::IoUnavailable:
    case Reason::DurabilityUnsupported: return Import::Unavailable;
    default: return Import::IdentityMismatch;
    }
}

Json operation(std::string_view kind, std::string_view state, Reason reason, bool committed,
               const runtime::DurableCheckpointStats& stats = {}, std::string_view origin = "not_checked") {
    return {{"schema", "ninfer-durable-operation/1"}, {"operation", kind}, {"state", state},
        {"reason", runtime::durable_reason_name(reason)}, {"committed", committed}, {"origin", origin},
        {"frontier_tokens", stats.frontier_tokens}, {"restored_tokens", stats.restored_tokens},
        {"payload_bytes", stats.payload_bytes}, {"points", stats.points}, {"states", stats.states},
        {"pages", stats.pages}};
}

bool same_records(const OpenAIResponseStoreSnapshot& live, const OpenAIResponseStoreSnapshot& disk) {
    // Records are immutable by public ID. Disk and live publication orders are incomparable.
    return live.replay_only == disk.replay_only && live.latest_response_id == disk.latest_response_id &&
           std::ranges::equal(live.records, disk.records, {}, &StoredOpenAIResponse::id, &StoredOpenAIResponse::id);
}

bool lacks_native_endpoint(Reason reason) {
    return reason == Reason::SessionNotIndexed || reason == Reason::TagMismatch;
}

} // namespace

SessionCheckpointService::SessionCheckpointService(SessionCheckpointStore store, SessionCheckpointBindings bindings,
                                                   SessionCheckpointServiceOptions options, Receipt emit,
                                                   AutomaticCheckpointQueue::Now now)
    : store_(std::move(store)), bindings_(require_bindings(std::move(bindings))), options_(std::move(options)),
      emit_(std::move(emit)),
      automatic_(
          store_.queue_signal(),
          [this](auto session, auto tag) { return automatic_save(session, tag); },
          [this] { return CheckpointSaveProgress{bindings_.engine_progress(), publication_.load(), storage_.load(),
                                                 store_.proof_confirmations()}; },
          [this](CheckpointQueueWake cause) { notify_engine(cause); },
          [this](const auto& abandonment) { return pressure_abandoned(abandonment); }, std::move(now)) {
    if (!emit_) throw std::invalid_argument("checkpoint service requires a receipt sink");
    if (!options_.principal_scope.starts_with("principal:") ||
        !checkpoint_digest(std::string_view(options_.principal_scope).substr(10)))
        throw std::invalid_argument("checkpoint service requires the configured principal scope");
}

SessionCheckpointService::~SessionCheckpointService() { automatic_.drain(); }

void SessionCheckpointService::receipt(const Json& value) const noexcept {
    try { emit_(value); } catch (...) {}
}

bool SessionCheckpointService::pressure_abandoned(const PressureAbandonment& abandonment) const {
    auto value = operation("pressure", "abandoned", abandonment.reason, false);
    value["attempts"] = abandonment.attempts;
    value["elapsed_ms"] = abandonment.elapsed_ms;
    value["abandoned_total"] = abandonment.total;
    value["limit"] = pressure_abandon_limit_name(abandonment.limit);
    return emit_(value);
}

runtime::DurableImportResult SessionCheckpointService::restore(
    std::string_view session, std::optional<std::string_view> required,
    std::optional<std::string> principal, bool reuse, bool participates) {
    std::string_view origin = "not_checked";
    bool replay_only = false;
    runtime::DurableImportResult result;
    try {
        result = [&]() -> runtime::DurableImportResult {
            if (!reuse || !participates) return {Import::PolicyDisabled, Reason::CacheDisabled};
            if (automatic_.stopping()) return {Import::PolicyDisabled, Reason::Cancelled};
            if (!principal || *principal != options_.principal_scope || !checkpoint_digest(session))
                return {Import::IdentityMismatch, Reason::RequiredResponseMissing};
            auto operation = session_operation(session);
            std::unique_lock lock(*operation, std::try_to_lock);
            if (!lock) return {Import::Unavailable, Reason::TransactionBusy};
            auto guard = bindings_.begin_restore(session);
            if (!guard) return {Import::Unavailable, Reason::TransactionBusy};
            runtime::DurableImportTarget target{.session_sha256 = std::string(session),
                .expected_epoch = bindings_.session_epoch(session), .shared_reuse_scope = std::move(principal),
                .allow_prefix_reuse = reuse, .cache_participation = participates};
            auto loaded = store_.load(session, required);
            if (!loaded.checkpoint) return {import_state(loaded.reason), loaded.reason};
            auto& checked = *loaded.checkpoint;
            origin = checked.origin_authenticated ? "authenticated" : "unauthenticated";
            if (!checked.origin_authenticated) return {Import::PolicyDisabled, Reason::OriginRequired};
            replay_only = checked.responses.replay_only;
            if (replay_only) return guard->commit(std::move(checked.responses), nullptr);
            target.expected_tag = checked.responses.latest_response_id;
            auto prepared = bindings_.prepare_import(target, *checked.engine, store_.identity().runtime(),
                                                     checked.expected_engine, store_.limits());
            runtime::DurableImportResult committed;
            if (prepared.state != Prepare::Prepared) {
                auto state = Import::Unavailable;
                switch (prepared.state) {
                case Prepare::CapacityRefused: state = Import::CapacityRefused; break;
                case Prepare::Corrupt: state = Import::Corrupt; break;
                case Prepare::IdentityMismatch: state = Import::IdentityMismatch; break;
                case Prepare::PolicyDisabled: state = Import::PolicyDisabled; break;
                case Prepare::Unavailable: case Prepare::Prepared: break;
                }
                committed = {state, prepared.reason};
            } else if (!checked.engine->verify_complete()) {
                // No adapter can publish on a provisional or failed byte pass.
                const auto reason = checked.engine->failure_reason();
                committed = reason == Reason::None ? runtime::DurableImportResult{Import::Unavailable, Reason::IoUnavailable}
                                                   : runtime::DurableImportResult{import_state(reason), reason};
            } else if (prepared.prepared) {
                committed = guard->commit(std::move(checked.responses), prepared.prepared.get());
            }
            if (prepared.prepared && committed.state != Import::Imported) prepared.prepared->abort();
            if (committed.state == Import::Corrupt) store_.quarantine(checked.version, committed.reason);
            return committed;
        }();
    } catch (...) {
        const auto reason = caught_reason();
        result = {import_state(reason), reason};
    }
    if (result.state == Import::Imported && result.reason == Reason::None) publication_changed();
    if (replay_only) result.stats = {};
    try {
        auto value = operation("restore", import_name(result.state), result.reason,
            result.state == Import::Imported && result.reason == Reason::None, result.stats, origin);
        if (replay_only) value["replay_only"] = true;
        receipt(value);
    } catch (...) {}
    return result;
}

std::shared_ptr<std::mutex> SessionCheckpointService::session_operation(std::string_view session) {
    std::lock_guard lock(operations_mutex_);
    std::erase_if(operations_, [](const auto& item) { return item.second.expired(); });
    auto& weak = operations_[std::string(session)];
    if (auto operation = weak.lock()) return operation;
    auto operation = std::make_shared<std::mutex>();
    weak = operation;
    return operation;
}

SessionCheckpointService::Save SessionCheckpointService::save_session(
    std::string_view session, std::optional<std::string_view> expected, Intent intent, bool allow_covered) {
    Save outcome;
    try {
        if (!checkpoint_digest(session)) {
            outcome.result.reason = Reason::NoSessionRecords;
            return outcome;
        }
        auto operation = session_operation(session);
        std::lock_guard lock(*operation);
        const auto snapshot = bindings_.snapshot(session);
        if (!snapshot) {
            outcome.result.reason = Reason::NoSessionRecords;
            return outcome;
        }
        if (snapshot->client_session_sha256 != session) {
            outcome.result.reason = Reason::ForeignSessionCollision;
            return outcome;
        }
        outcome.tag = snapshot->latest_response_id;
        outcome.replay_only = snapshot->replay_only;
        if (expected && outcome.tag != *expected) {
            outcome.result.state = Export::Stale;
            outcome.result.reason = Reason::TagMismatch;
            return outcome;
        }
        if (allow_covered && store_.may_hold(session)) {
            auto disk = store_.load(session, outcome.tag);
            if (disk.checkpoint && disk.checkpoint->origin_authenticated &&
                same_records(*snapshot, disk.checkpoint->responses)) {
                outcome.covered = true;
                outcome.result.generation = std::move(disk.checkpoint->generation);
                return outcome;
            }
        }
        if (snapshot->replay_only) {
            // This marker is produced only by an already-published DELETE. Do not rewrite
            // or relabel the survivor during an ordinary/final save if it has lost coverage.
            outcome.result.reason = Reason::SessionNotIndexed;
            return outcome;
        }
        outcome.result = store_.save(*snapshot, [&](auto& writer) {
            return bindings_.export_session(session, outcome.tag, writer, store_.limits(), intent);
        }, [&](auto epoch, const auto& replace) {
            return bindings_.publish_export(session, outcome.tag, std::move(epoch), replace);
        });
    } catch (...) { outcome.result.reason = caught_reason(); }
    return outcome;
}

Json SessionCheckpointService::save_receipt(const Save& outcome) const {
    const auto& result = outcome.result;
    const bool committed = result.committed();
    auto value = operation("save", committed ? "exported" : result.state == Export::Stale ? "stale" : "refused",
        result.reason, committed, result.engine, committed ? "authenticated" : "not_checked");
    if (committed) value["dir_sync"] = "fsync";
    const auto& reclaim = result.reclaim;
    if (reclaim.considered) {
        value["prepare_attempts"] = reclaim.prepare_attempts;
        value["reclaimed_owners"] = reclaim.reclaimed_owners;
        value["reclaim_declined"] = reclaim.reclaim_declined;
        value["reclaimed_cache_steps"] = reclaim.reclaimed_cache_steps;
        value["reclaimed_host_bytes"] = reclaim.reclaimed_host_bytes;
    }
    return value;
}

Json SessionCheckpointService::save(std::string_view session) {
    auto saved = automatic_.stopping() ? Save{.result = {.reason = Reason::Cancelled}}
                                       : save_session(session, {}, Intent::Explicit, false);
    if (saved.result.committed()) {
        automatic_.published(session, saved.tag);
        storage_changed();
    }
    auto value = save_receipt(saved);
    receipt(value);
    return value;
}

void SessionCheckpointService::notify_engine(CheckpointQueueWake cause) const noexcept {
    if (cause == CheckpointQueueWake::ProofConfirmed) {
        const auto confirmed = store_.proof_confirmations();
        auto announced = announced_proofs_.load();
        do {
            if (announced >= confirmed) return;
        } while (!announced_proofs_.compare_exchange_weak(announced, confirmed));
    }
    try { bindings_.notify_engine(); } catch (...) {}
}

Json SessionCheckpointService::status(std::string_view session) const {
    auto result = store_.status(session);
    // Do not wait for an unrelated producer's export or receipt to finish.
    notify_engine(CheckpointQueueWake::ProofConfirmed);
    return result;
}

SessionCheckpointEraseResult SessionCheckpointService::erase(std::string_view session) {
    if (automatic_.stopping()) return {false, Reason::Cancelled};
    if (!checkpoint_digest(session)) return {};
    try {
        auto operation = session_operation(session);
        std::lock_guard lock(*operation);
        const auto loaded = store_.load(session);
        if (!loaded.checkpoint)
            return {false, loaded.state == Load::Missing ? Reason::None : loaded.reason};
        if (!loaded.checkpoint->origin_authenticated) return {false, Reason::OriginRequired};
        const auto result = store_.erase(session, loaded.checkpoint->version);
        if (result.erased) storage_changed();
        return result;
    } catch (...) { return {false, caught_reason()}; }
}

SessionCheckpointEraseResult SessionCheckpointService::erase_response(std::string_view session, std::string_view id) {
    if (automatic_.stopping()) return {false, Reason::Cancelled};
    if (!checkpoint_digest(session) || !checkpoint_response_id(id)) return {};
    try {
        auto operation = session_operation(session);
        std::lock_guard lock(*operation);
        auto transaction = bindings_.begin_delete(session, id);
        if (!transaction) return {false, Reason::TransactionBusy};
        auto loaded = store_.load(session);
        if (!loaded.checkpoint && loaded.state != Load::Missing) return {false, loaded.reason};
        auto& disk = loaded.checkpoint;
        if (disk && !disk->origin_authenticated) return {false, Reason::OriginRequired};
        const auto expected = disk ? disk->version : SessionCheckpointVersion{};
        auto prepared = transaction->prepare(disk ? &disk->responses : nullptr);
        if (!prepared.found || prepared.reason != Reason::None) return {false, prepared.reason};
        bool changed_disk = false;
        if (!prepared.survivors) {
            const auto result = transaction->commit(false, [&] {
                const auto erased = store_.erase(session, expected);
                changed_disk = erased.erased;
                return runtime::DurablePublicationResult{
                    erased.reason == Reason::None ? Export::Exported : Export::Refused, erased.reason};
            });
            if (result.state != Export::Exported || result.reason != Reason::None) return {false, result.reason};
        } else {
            auto& survivors = *prepared.survivors;
            if (survivors.client_session_sha256 != session) return {false, Reason::ForeignSessionCollision};
            Save outcome{.tag = survivors.latest_response_id};
            const auto stage = [&] {
                return store_.save(survivors, [&](auto& writer) {
                    return bindings_.export_session(session, outcome.tag, writer, store_.limits(), Intent::Survivor);
                }, [&](auto epoch, const auto& replace) {
                    return transaction->commit(survivors.replay_only, [&] {
                        if (!survivors.replay_only)
                            return bindings_.publish_export(session, outcome.tag, std::move(epoch), replace);
                        const bool ok = replace();
                        return runtime::DurablePublicationResult{ok ? Export::Exported : Export::Refused,
                                                                 ok ? Reason::None : Reason::IoUnavailable};
                    });
                }, expected);
            };
            outcome.result = stage();
            if (!survivors.replay_only && !outcome.result.committed() && lacks_native_endpoint(outcome.result.reason)) {
                // The native endpoint is genuinely absent, not busy, stale-revision or out of space.
                survivors.replay_only = true;
                outcome.result = stage();
            }
            try { receipt(save_receipt(outcome)); } catch (...) {}
            if (!outcome.result.committed()) return {false, outcome.result.reason};
            changed_disk = true;
        }
        if (changed_disk) storage_changed();
        publication_changed();
        return {true, Reason::None};
    } catch (...) { return {false, caught_reason()}; }
}

void SessionCheckpointService::response_stored(std::string_view session, std::string_view tag,
                                               std::uint32_t frontier_tokens) noexcept {
    if (!checkpoint_digest(session) || !checkpoint_response_id(tag)) return;
    try { bindings_.response_stored(session, tag); } catch (...) { publication_changed(); return; }
    publication_changed();
    if (!automatic_.stopping()) {
        const bool worthwhile = options_.autosave &&
            checkpoint_worth_saving(frontier_tokens, options_.min_tokens, store_.may_hold(session));
        try {
            // An older handler can publish after a newer one. Notify Engine about the
            // exact completed tag above, but autosave only the store's live endpoint.
            if (const auto latest = bindings_.latest_tag(session))
                automatic_.completed_turn(session, latest->tag, latest->publication_order, worthwhile);
        } catch (...) {}
    }
}

void SessionCheckpointService::publication_changed() noexcept {
    publication_.fetch_add(1);
    automatic_.progress_changed();
    try { bindings_.notify_engine(); } catch (...) {}
}

void SessionCheckpointService::engine_progress_changed() noexcept { automatic_.progress_changed(); }

void SessionCheckpointService::storage_changed() noexcept {
    storage_.fetch_add(1);
    automatic_.progress_changed();
    try { bindings_.notify_engine(); } catch (...) {}
}

AutomaticCheckpointResult SessionCheckpointService::automatic_save(
    std::string_view session, std::optional<std::string_view> expected) {
    if (expected) {
        // Disk coverage may still be valid if a stored endpoint was evicted from RAM.
        const auto publication = bindings_.publication(session, *expected);
        if (publication != CheckpointResponsePublication::Stored) {
            if (publication == CheckpointResponsePublication::Publishing)
                return {std::string(*expected), Reason::TransactionBusy, true};
            return {std::string(*expected), store_.load(session, *expected).native_coverage(*expected)};
        }
    }
    auto saved = save_session(session, expected, Intent::Automatic, true);
    if (saved.result.committed()) storage_changed();
    if (!saved.covered) {
        try { receipt(save_receipt(saved)); } catch (...) {}
    }
    const auto reason = saved.covered || saved.result.committed()
        ? (expected && saved.replay_only ? Reason::SessionNotIndexed : Reason::None)
        : saved.result.reason;
    if (saved.tag.empty() && expected) saved.tag = *expected;
    return {std::move(saved.tag), reason, false,
            reason == Reason::Capacity && saved.result.reclaim.host_shortage == runtime::DurableHostShortage::Busy,
            saved.result.pinned_quota};
}

void SessionCheckpointService::save_before_eviction(std::span<runtime::PressureCheckpointVictim> victims) noexcept {
    if (options_.pressure_save) return automatic_.save_before_eviction(victims);
    const bool stop = automatic_.stopping();
    for (auto& victim : victims) {
        victim.outcome = stop ? runtime::PressureCheckpointOutcome::Pending : runtime::PressureCheckpointOutcome::Settled;
        victim.reason = stop ? Reason::None : Reason::StoreDisabled;
    }
}

void SessionCheckpointService::invalidate_saved(std::string_view session, std::string_view tag) noexcept {
    automatic_.invalidate_saved(session, tag);
}

std::unique_ptr<runtime::ReclaimableSessionProof>
SessionCheckpointService::pin_recoverable(std::string_view session, std::string_view tag) const noexcept {
    auto result = store_.pin_recoverable(session, tag);
    notify_engine(CheckpointQueueWake::ProofConfirmed);
    return result;
}

bool SessionCheckpointService::write_shutdown_report(const ShutdownCheckpointSummary& summary) const noexcept {
    if (options_.shutdown_report.empty()) return true;
    try {
        static std::atomic<std::uint64_t> report_sequence{0};
        const auto path = std::filesystem::absolute(options_.shutdown_report);
        const auto dir = io::DurableDirectory::open_root(path.parent_path(), true);
        const auto temporary = ".shutdown-" + std::to_string(::getpid()) + "-" +
                               std::to_string(report_sequence.fetch_add(1));
        const Json report{{"artifact_type", "ninfer_serve_shutdown_report"}, {"schema_version", 1},
            {"launch_id", options_.shutdown_launch_id}, {"saved", summary.saved}, {"skipped", summary.skipped},
            {"refused", summary.refused}, {"complete", summary.complete()}};
        const auto text = report.dump() + "\n";
        auto file = dir.create_file(temporary);
        try {
            file.write_exact(std::as_bytes(std::span(text)));
            file.sync();
            file.close();
            dir.rename(temporary, dir, path.filename().native(), true);
            dir.sync();
        } catch (...) {
            try { (void)dir.remove_tree(temporary); } catch (...) {}
            throw;
        }
        return true;
    } catch (...) { return false; }
}

bool SessionCheckpointService::final_save() noexcept {
    std::lock_guard lock(final_mutex_);
    if (final_result_) return *final_result_;
    automatic_.request_stop();
    ShutdownCheckpointSummary summary;
    std::vector<std::string> sessions;
    struct Coverage { std::string digest, generation; bool published; };
    std::vector<Coverage> coverage;
    try {
        sessions = bindings_.session_digests();
        coverage.reserve(sessions.size());
    } catch (...) { sessions.clear(); ++summary.refused; }
    automatic_.drain();
    const auto count = [&](std::string& session, Save saved) {
        if (saved.result.committed()) ++summary.saved;
        else if (saved.covered || saved.result.reason == Reason::NoSessionRecords) ++summary.skipped;
        else ++summary.refused;
        if (!saved.covered) {
            try { receipt(save_receipt(saved)); } catch (...) {}
        }
        if (saved.result.committed() || saved.covered)
            coverage.push_back({std::move(session), std::move(saved.result.generation), saved.result.committed()});
    };
    // Reuse the frozen list as the retry list; no allocation between accounting and retry.
    std::size_t retry = 0;
    for (std::size_t i = 0; i < sessions.size(); ++i) {
        auto saved = save_session(sessions[i], {}, Intent::Final, true);
        const bool capacity = saved.result.reason == Reason::Capacity;
        count(sessions[i], std::move(saved));
        if (capacity) {
            if (retry != i) sessions[retry] = std::move(sessions[i]);
            ++retry;
        }
    }
    if (summary.saved) {
        for (std::size_t i = 0; i < retry; ++i) {
            --summary.refused;
            count(sessions[i], save_session(sessions[i], {}, Intent::Final, true));
        }
    }
    // A later final save can evict an earlier one. Only count authority still present
    // after both passes; do not pin every session's directories for the duration of Stop.
    for (const auto& entry : coverage) {
        const auto disk = store_.load(entry.digest);
        if (!disk.checkpoint || disk.checkpoint->generation != entry.generation) {
            --(entry.published ? summary.saved : summary.skipped);
            ++summary.refused;
        }
    }
    const bool reported = write_shutdown_report(summary);
    final_result_ = summary.complete() && reported;
    return *final_result_;
}

} // namespace ninfer::serve
