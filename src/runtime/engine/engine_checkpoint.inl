#pragma once
#include "runtime/engine/checkpoint_space.h"

namespace ninfer::runtime {
namespace {
namespace native = models::context::durable;
using CheckpointError = native::Error;
using Reason = DurableReason;

DurableCheckpointStats checkpoint_stats(const DurableCheckpointSet& set,
                                        const ContinuationCheckpointReader& reader,
                                        const DurableCheckpointStats& expected) {
    const auto index = reader.file_descriptor("engine/index.cbor");
    if (!index || set.endpoint >= set.points.size())
        throw CheckpointError(Reason::InvalidIndex, "missing checkpoint endpoint");
    const auto frontier = set.points[set.endpoint].main_frontier;
    DurableCheckpointStats stats{frontier, frontier, index->bytes,
        static_cast<std::uint32_t>(set.points.size()), static_cast<std::uint32_t>(set.states.size())};
    for (const auto& pool : set.pools) {
        if (pool.pages.size() > UINT32_MAX - stats.pages)
            throw CheckpointError(Reason::MetadataLimit, "checkpoint page count overflow");
        stats.pages += pool.pages.size();
    }
    for (const auto& file : set.payloads) {
        if (file.bytes > UINT64_MAX - stats.payload_bytes)
            throw CheckpointError(Reason::InvalidIndex, "checkpoint payload extent overflow");
        stats.payload_bytes += file.bytes;
    }
    if (stats.frontier_tokens != expected.frontier_tokens || stats.restored_tokens != expected.restored_tokens ||
        stats.payload_bytes != expected.payload_bytes)
        throw CheckpointError(Reason::InvalidIndex, "manifest and delivered native set disagree");
    return stats;
}

DurablePrepareState classify_prepare(Reason reason) {
    switch (reason) {
    case Reason::CacheDisabled: return DurablePrepareState::PolicyDisabled;
    case Reason::FingerprintMismatch: case Reason::UnsupportedCodec: case Reason::ForeignSessionCollision:
        return DurablePrepareState::IdentityMismatch;
    case Reason::Capacity: case Reason::StagingLimit: case Reason::MetadataLimit:
        return DurablePrepareState::CapacityRefused;
    case Reason::InvalidIndex: case Reason::PayloadSizeMismatch: case Reason::PayloadDigestMismatch:
        return DurablePrepareState::Corrupt;
    default: return DurablePrepareState::Unavailable;
    }
}

// The adapter and the Engine object can disappear independently of an outstanding K4 guard.
// Keep the core alive until the reservation is returned to the worker.
template<class Lease, class Adoption>
class PendingImport final : public DurableEngineImport {
public:
    template<class Core>
    PendingImport(std::shared_ptr<void> owner, Core& core) : keep_alive(std::move(owner)), lease(core) {}
    std::shared_ptr<void> keep_alive;
    Lease lease;
    std::unique_ptr<Adoption> adoption;
    std::function<DurableImportResult()> finish;
    DurableImportResult commit() noexcept override {
        if (!lease.native) return {.reason = Reason::Cancelled};
        try {
            auto result = finish();
            lease.retire();
            return result;
        } catch (...) { abort(); return {}; }
    }
    void abort() noexcept override { lease.retire(); }
};

models::frontend::PreparedSessionKey checkpoint_scope(std::string_view name) {
    models::frontend::PreparedSessionKey key;
    if (name.size() > key.bytes.size())
        throw CheckpointError(Reason::ForeignSessionCollision, "invalid private checkpoint scope");
    std::copy(name.begin(), name.end(), key.bytes.begin());
    key.size = name.size();
    return key;
}
} // namespace

DurableNativeLayout CheckpointEngineAccess::checkpoint_layout(const Engine& engine) {
    return *engine.impl_->durable_core().instance_.session->checkpoint_layout();
}

DurableFrontendIdentity CheckpointEngineAccess::frontend_identity(const Engine& engine) {
    const auto& f = engine.impl_->durable_core().instance_.frontend.loaded_identity();
    return {f.template_sha256, f.tokenizer_sha256, f.resources_sha256, f.vision_preprocessing,
            std::string(f.parser_codec), std::string(f.identity_codec)};
}

DurableEngineIdentity CheckpointEngineAccess::engine_identity(const Engine& engine) {
    (void)engine.impl_->durable_core();
    const auto& o = engine.options();
    const auto& pools = engine.description().context_pools;
    const auto device = std::ranges::find(pools, ContextMemoryDomain::Device, &ContextPoolCapacity::domain);
    if (device == pools.end() || device->rank != 0)
        throw CheckpointError(Reason::UnsupportedCodec, "no local Device context pool");
    return {o.max_context, device->capacity_bytes, kv_cache_profile_info(o.kv_cache).name,
            linear_state_dtype_name(o.linear_state_dtype), o.max_concurrency, o.prefill_chunk,
            product::speculative_backend_name(o.speculative.backend), o.speculative.draft_tokens,
            product::speculative_length_policy_name(o.speculative.length_policy),
            o.speculative.proposal_head == ProposalHead::Optimized ? "optimized" : "full",
            o.enable_vision, o.use_cuda_graph, false};
}

DurableSessionEpoch CheckpointEngineAccess::session_epoch(Engine& engine, std::string_view digest) {
    return engine.impl_->durable_core().sessions_.epoch(digest);
}
std::uint64_t CheckpointEngineAccess::publication_order(const GenerationHandle& handle) {
    return handle.impl_ ? handle.impl_->publication_order() : 0;
}
void CheckpointEngineAccess::set_checkpoint_tag(PreparedPrompt& prompt, std::string_view tag) {
    if (!prompt.impl_) throw std::invalid_argument("empty prepared checkpoint prompt");
    if (prompt.impl_->allow_durable_publication && !prompt.impl_->checkpoint_session.empty())
        prompt.impl_->checkpoint_tag = tag;
}
void CheckpointEngineAccess::settle_response(Engine& engine, std::string_view digest,
                                            std::string_view tag, bool stored) noexcept {
    if (tag.empty()) return;
    try {
        auto& core = engine.impl_->durable_core();
        using Call = Engine::Impl::DurableCore::CheckpointCall;
        auto gate = core.sessions_.get(digest);
        std::string candidate(tag);
        bool settled = false;
        while (!settled && core.checkpoint_call(Call::Control, [&] {
            std::unique_lock publishing(gate->publication, std::try_to_lock);
            if (!publishing) return;
            if (!stored) {
                const auto abandon = [&](const auto& request) {
                    if (request && request->checkpoint_gate && request->checkpoint_gate->digest == digest &&
                        request->checkpoint_tag == tag) request->checkpoint_tag.clear();
                };
                for (const auto& r : core.slots_) abandon(r);
                for (const auto& r : core.paused_) abandon(r);
                if (core.materializing_) abandon(core.materializing_->request);
                std::lock_guard lock(core.queue_mutex_);
                for (const auto& r : core.pending_) abandon(r);
            }
            core.resolve_checkpoint_response(digest, std::move(candidate), stored);
            settled = true;
        })) {
            // Only the HTTP caller may wait for a same-session pointer replacement.
            // Drop the latch before enqueuing the next command.
            if (!settled) { std::lock_guard finished(gate->publication); }
        }
    } catch (...) {
        // Failure to acknowledge leaves the previous owner authoritative.
    }
}
void CheckpointEngineAccess::response_stored(Engine& e, std::string_view s, std::string_view t) noexcept {
    settle_response(e, s, t, true);
}
void CheckpointEngineAccess::response_abandoned(Engine& e, std::string_view s, std::string_view t) noexcept {
    settle_response(e, s, t, false);
}
void CheckpointEngineAccess::response_deleted(Engine& engine, std::string_view digest, std::string_view tag) {
    auto& core = engine.impl_->durable_core();
    if (auto gate = core.sessions_.find(digest)) {
        // Only the caller may wait for a pointer fsync. Worker publication
        // commands try-lock this latch; none block the queued control command.
        std::lock_guard publishing(gate->publication);
        using Call = Engine::Impl::DurableCore::CheckpointCall;
        core.checkpoint_call(Call::Control, [&] {
            if (core.resources_.retire_name(*gate, tag)) core.checkpoint_wake();
        });
    }
}

DurablePublicationResult CheckpointEngineAccess::publish_export(Engine& engine,
    std::string_view digest, std::string_view tag, DurableSessionEpoch epoch,
    const std::function<bool()>& replace_sync) {
    return engine.impl_->durable_core().sessions_.publish(digest, tag, epoch, replace_sync);
}

void CheckpointEngineAccess::initialize_pressure(Engine& engine) {
    auto& core = engine.impl_->durable_core();
    std::call_once(core.pressure_init_, [&] {
        auto pressure = std::make_unique<CheckpointPressure>(
            [&session = *core.instance_.session, frontend = frontend_identity(engine),
             effective = engine_identity(engine)](ReclaimableSessionProof& proof, const DurableLimits& cap) {
                const auto& f = proof.fingerprint();
                if (f.native_layout != *session.checkpoint_layout() || f.frontend != frontend ||
                    f.engine != effective) return false;
                auto reader = proof.reader();
                if (!reader) return false;
                auto limits = proof.limits();
                limits.staging_bytes = std::min(limits.staging_bytes, cap.staging_bytes);
                limits.manifest_bytes = std::min(limits.manifest_bytes, cap.manifest_bytes);
                limits.max_files = std::min(limits.max_files, cap.max_files);
                limits.max_points = std::min(limits.max_points, cap.max_points);
                auto set = native::read_index(*reader, limits);
                (void)checkpoint_stats(set, *reader, proof.expected_stats());
                session.validate_checkpoint_import(set, *reader, limits);
                return true;
            }, [&core] { core.checkpoint_wake(); });
        using Call = Engine::Impl::DurableCore::CheckpointCall;
        if (!core.checkpoint_call(Call::Control, [&] {
                core.checkpoint_pressure_ = std::move(pressure);
                core.resources_.pressure = core.checkpoint_pressure_.get();
                core.pressure_view_.store(core.resources_.pressure);
            })) throw CheckpointError(Reason::Cancelled, "checkpoint worker stopped");
    });
}
void CheckpointEngineAccess::set_pressure_checkpoint_handler(Engine& engine,
    std::shared_ptr<PressureCheckpointHandler> handler) {
    initialize_pressure(engine);
    auto& core = engine.impl_->durable_core();
    core.pressure_view_.load()->handler(std::move(handler));
    core.checkpoint_wake();
}
void CheckpointEngineAccess::set_reclaimable_session_oracle(Engine& engine,
    std::shared_ptr<const ReclaimableSessionOracle> oracle) {
    initialize_pressure(engine);
    auto& core = engine.impl_->durable_core();
    core.pressure_view_.load()->oracle(std::move(oracle));
    core.checkpoint_wake();
}
std::uint64_t CheckpointEngineAccess::checkpoint_progress(const Engine& engine) noexcept {
    try { return engine.impl_->durable_core().durable_progress_.load(); }
    catch (const CheckpointError&) { return 0; }
}
void CheckpointEngineAccess::notify_checkpoint_progress(Engine& engine) noexcept {
    try {
        auto& core = engine.impl_->durable_core();
        if (auto* pressure = core.pressure_view_.load()) pressure->notified();
        core.checkpoint_wake();
    } catch (const CheckpointError&) {}
}

DurablePrepareResult CheckpointEngineAccess::prepare_import(Engine& engine,
    const DurableImportTarget& target, const ContinuationCheckpointReader& reader,
    const RuntimeFingerprintV2& trusted, const DurableCheckpointStats& expected,
    const DurableLimits& limits) {
    try {
        if (!target.allow_prefix_reuse || !target.cache_participation || !engine.options().context_cache.enabled)
            throw CheckpointError(Reason::CacheDisabled, "checkpoint import disabled");
        if (!session_digest(target.session_sha256) || target.expected_tag.empty())
            throw CheckpointError(Reason::ForeignSessionCollision, "invalid checkpoint target");
        if (target.shared_reuse_scope) {
            std::string_view scope = *target.shared_reuse_scope;
            if (!scope.starts_with("principal:") || !session_digest(scope.substr(10)))
                throw CheckpointError(Reason::ForeignSessionCollision, "invalid shared checkpoint scope");
        }
        if (trusted.engine != engine_identity(engine) || trusted.native_layout != checkpoint_layout(engine) ||
            trusted.frontend != frontend_identity(engine))
            throw CheckpointError(Reason::FingerprintMismatch, "checkpoint differs from loaded runtime");
        auto& core = engine.impl_->durable_core();
        using Call = Engine::Impl::DurableCore::CheckpointCall;
        auto gate = core.sessions_.get(target.session_sha256);
        const auto eligible = [&] {
            return target.expected_epoch.gate == gate && target.expected_epoch.value == gate->observed() &&
                   !gate->active && (gate->tag.empty() || gate->tag == target.expected_tag);
        };
        {
            std::lock_guard lock(gate->mutex);
            if (!eligible()) throw CheckpointError(Reason::StalePublication, "target changed before restore");
        }
        auto set = native::read_index(reader, limits);
        native::validate(set, trusted.native_layout, limits);
        auto stats = checkpoint_stats(set, reader, expected);
        auto& session = *core.instance_.session;
        models::qwen4::Session::HostRequirement write{.state_images = stats.states};
        for (const auto& pool : set.pools) write.kv_pages.push_back(pool.pages.size());
        bool fits = false;
        if (!core.checkpoint_call(Call::Prepare, [&] {
                fits = session.can_place_host(write);
            })) throw CheckpointError(core.checkpoint_refusal(), "checkpoint worker unavailable");
        std::shared_ptr<const ContinuationCheckpointReader> fresh;
        DurableExportResult space;
        if (!fits) {
            // No eviction on behalf of an invalid incoming set. Validate delivered bytes,
            // then fill using a new pass on that same pinned generation.
            session.validate_checkpoint_import(set, reader, limits);
            fresh = reader.fresh_reader();
            if (!fresh) throw CheckpointError(Reason::IoUnavailable, "cannot reopen pinned generation");
            auto verified = native::read_index(*fresh, limits);
            (void)checkpoint_stats(verified, *fresh, expected);
            set = std::move(verified);
            checkpoint_space(core, core.resources_, session, *gate, true, limits,
                [&](auto&) { return write; }, [&] {
                    std::lock_guard lock(gate->mutex);
                    if (!eligible()) throw CheckpointError(Reason::StalePublication, "restore target changed");
                    return core.resources_.export_points(*gate);
                }, space);
        }
        using Adoption = std::remove_reference_t<decltype(core.resources_)>::Adoption;
        using Lease = Engine::Impl::DurableCore::CheckpointLease<models::qwen4::CheckpointImport>;
        auto operation = std::make_unique<PendingImport<Lease, Adoption>>(engine.impl_, core);
        auto scope = checkpoint_scope("http:" + target.session_sha256);
        auto shared = target.shared_reuse_scope ? std::optional(checkpoint_scope(*target.shared_reuse_scope)) : std::nullopt;
        operation->finish = [p = operation.get(), &core, gate, target, stats]
            () -> DurableImportResult {
            DurableImportResult result{.reason = Reason::Cancelled};
            core.checkpoint_call(Call::Control, [&] {
                std::unique_lock publishing(gate->publication, std::try_to_lock);
                if (!publishing) { result.reason = Reason::TransactionBusy; return; }
                std::lock_guard lock(gate->mutex);
                if (target.expected_epoch.gate != gate || target.expected_epoch.value != gate->epoch ||
                    gate->active || (!gate->tag.empty() && gate->tag != target.expected_tag)) {
                    result.reason = Reason::StalePublication;
                    return;
                }
                std::uint64_t order;
                {
                    std::lock_guard q(core.queue_mutex_);
                    if (!core.next_publication_order_) throw std::overflow_error("publication order exhausted");
                    order = core.next_publication_order_++;
                }
                if (core.resources_.install_import(*p->adoption, order,
                    [&] { return core.instance_.session->commit_import(*p->lease.native); }))
                    result = {DurableImportState::Imported, Reason::None, stats};
                else result.reason = Reason::TransactionBusy;
            });
            return result;
        };
        if (!core.checkpoint_call(Call::Prepare, [&] {
                std::lock_guard lock(gate->mutex);
                if (!eligible()) throw CheckpointError(Reason::StalePublication, "target changed during restore");
                operation->lease.native.emplace(core.instance_.session->prepare_checkpoint_import(std::move(set), limits));
                operation->lease.acquired();
            })) throw CheckpointError(core.checkpoint_refusal(), "checkpoint worker unavailable");
        operation->lease.native->fill(fresh ? *fresh : reader);
        if (!core.checkpoint_call(Call::Control, [&] {
                operation->adoption = core.resources_.prepare_adoption(gate, target.expected_tag, scope, shared,
                                                         operation->lease.native->stage());
            }))
            throw CheckpointError(Reason::Cancelled, "checkpoint worker stopped during restore");
        return {DurablePrepareState::Prepared, Reason::None, std::move(operation)};
    } catch (const CheckpointError& e) { return {classify_prepare(e.reason), e.reason}; }
      catch (const std::bad_alloc&) { return {DurablePrepareState::CapacityRefused, Reason::Capacity}; }
      catch (const std::exception&) { return {}; }
}

DurableExportResult CheckpointEngineAccess::export_session(Engine& engine, std::string_view digest,
    std::string_view tag, ContinuationCheckpointWriter& writer, const DurableLimits& limits,
    DurableSaveIntent intent) noexcept {
    DurableExportResult result;
    try {
        if (tag.empty()) throw CheckpointError(Reason::EmptyTag, "empty export tag");
        if (!engine.options().context_cache.enabled)
            throw CheckpointError(Reason::CacheDisabled, "checkpoint export disabled");
        auto& core = engine.impl_->durable_core();
        using Call = Engine::Impl::DurableCore::CheckpointCall;
        using Memory = models::context::ContextMemory;
        auto gate = core.sessions_.get(digest);
        Engine::Impl::DurableCore::CheckpointLease<models::qwen4::CheckpointExport> lease(core);
        auto& operation = lease.native;
        auto& session = *core.instance_.session;
        const auto points = [&] {
            std::lock_guard lock(gate->mutex);
            if (result.captured_epoch.gate && gate->observed() != result.captured_epoch.value)
                throw CheckpointError(Reason::StalePublication, "capture epoch changed");
            auto handles = core.resources_.export_points(*gate);
            if (handles.empty()) throw CheckpointError(Reason::SessionNotIndexed, "no retained native endpoint");
            if (tag != gate->tag) throw CheckpointError(Reason::TagMismatch, "resident endpoint differs");
            result.captured_epoch = {gate->observed(), gate};
            return handles;
        };
        if (!core.checkpoint_call(Call::Prepare, [&] {
                auto handles = points();
                ++result.reclaim.prepare_attempts;
                try { operation.emplace(session.prepare_checkpoint_export(handles, limits, Memory::Host)); }
                catch (const CheckpointError& e) {
                    if (e.reason != Reason::Capacity) throw;
                    return;
                }
                lease.acquired();
            })) throw CheckpointError(core.checkpoint_refusal(), "checkpoint worker unavailable");
        if (!operation) {
            checkpoint_space(core, core.resources_, session, *gate,
                intent == DurableSaveIntent::Explicit || intent == DurableSaveIntent::Final, limits,
                [&](auto& handles) { return session.checkpoint_export_host_requirements(handles); },
                points, result);
            bool copied = false;
            if (!core.checkpoint_call(Call::Prepare, [&] {
                    auto handles = points();
                    auto write = session.checkpoint_export_host_requirements(handles);
                    if (!write.empty() && session.can_place_host(write)) {
                        auto start = session.start_checkpoint_export_host_copy(handles);
                        if (start == ContextStart::Deferred)
                            throw CheckpointError(Reason::TransactionBusy, "checkpoint Host copy busy");
                        copied = start == ContextStart::Started;
                    }
                    if (!copied) {
                        ++result.reclaim.prepare_attempts;
                        operation.emplace(session.prepare_checkpoint_export(handles, limits, Memory::Device));
                        lease.acquired();
                    }
                })) throw CheckpointError(core.checkpoint_refusal(), "checkpoint worker unavailable");
            if (copied && !core.checkpoint_call(Call::Prepare, [&] {
                    auto handles = points();
                    ++result.reclaim.prepare_attempts;
                    operation.emplace(session.prepare_checkpoint_export(handles, limits, Memory::Device));
                    lease.acquired();
                })) throw CheckpointError(core.checkpoint_refusal(), "checkpoint copy could not retire");
        }
        result.stats = operation->write(writer);
        result.state = DurableExportState::Exported;
        result.reason = Reason::None;
    } catch (const CheckpointError& e) {
        result.reason = e.reason;
        if (e.reason == Reason::TransactionBusy) result.reclaim.host_shortage = DurableHostShortage::Busy;
        if (e.reason == Reason::TagMismatch || e.reason == Reason::StalePublication)
            result.state = DurableExportState::Stale;
    } catch (const std::bad_alloc&) { result.reason = Reason::Capacity; }
      catch (...) { result.reason = Reason::IoUnavailable; }
    return result;
}
} // namespace ninfer::runtime
