#include "models/qwen4/session/durable.h"
#include "models/qwen4/session/durable_layout.h"
#include "models/qwen4/session/durable_transfer.h"
#include "models/qwen4/session/internal.h"

#include <algorithm>
#include <unordered_set>

namespace ninfer::models::qwen4 {
namespace {
namespace codec = context::durable;
using namespace runtime;

struct Owner {
    explicit Owner(std::shared_ptr<detail::SessionImpl> p) : session(std::move(p)) {
        ++session->durable_operations;
    }
    ~Owner() {
        if (!--session->durable_operations && session->checkpoint_cleanup_pending) {
            session->checkpoints.clear();
            session->checkpoint_cleanup_pending = false;
        }
    }
    Owner(const Owner&) = delete;
    std::shared_ptr<detail::SessionImpl> session;
};

const DurableNativeLayout& layout(const detail::SessionImpl& s) {
    if (!s.plan.checkpoint_layout)
        throw codec::Error(DurableReason::UnsupportedCodec, "no local Qwen4 continuation codec");
    if (!s.shape.context_cache)
        throw codec::Error(DurableReason::CacheDisabled, "native context cache is disabled");
    return *s.plan.checkpoint_layout;
}

bool producer_busy(const detail::SessionImpl& s) {
    return s.operation || s.pause_reservation || s.compute || s.scoring || s.release_ticket ||
           s.directory.maintenance_active();
}

// Pin tentatively on the worker. If a shared tail now needs an unreserved COW page,
// roll back the export, not the acknowledged primary/piggyback or recovery grant.
bool conflicts_with_grant(const detail::SessionImpl& s) {
    for (const auto& row : s.sequences) {
        if (!row) continue;
        const auto peak = std::max(row->permit ? row->permitted_frontier : 0U, row->recovery_peak);
        if (peak <= row->continuation.metadata.main_frontier) continue;
        for (std::uint32_t pool = 0; pool < s.pool_count(); ++pool)
            if (s.additional_write_pages(*row, pool, peak)) return true;
    }
    return false;
}

std::unique_ptr<DurableTransfer> borrow(detail::SessionImpl& s, const DurableLimits& limits) {
    if (s.checkpoint_cleanup_pending || !s.executor)
        throw codec::Error(DurableReason::Cancelled, "Qwen4 session is stopping");
    if (producer_busy(s))
        throw codec::Error(DurableReason::TransactionBusy, "checkpoint requires retired producers");
    auto rank = s.plan.checkpoint_rank.lock();
    if (!rank) throw codec::Error(DurableReason::Cancelled, "local checkpoint rank has retired");
    return rank->borrow(limits.staging_bytes);
}

} // namespace

detail::CheckpointHostCopy detail::CheckpointHostCopy::quote(
        const context::ContextDirectory& directory, const Checkpoints& checkpoints,
        std::span<const CheckpointHandle> handles) {
    if (handles.empty() || handles.size() > kDurableMaxPoints)
        throw codec::Error(DurableReason::MetadataLimit, "invalid private checkpoint count");
    CheckpointHostCopy out;
    out.demand.kv_pages.resize(directory.pool_count());
    std::array<std::unordered_set<std::uint32_t>, 2> missing_pages;
    for (auto h : handles) {
        if (!checkpoints.valid(h))
            throw codec::Error(DurableReason::SessionNotIndexed, "private checkpoint retired");
        const auto& c = checkpoints.at(h);
        if (c.role == CheckpointRole::SharedPrefix)
            throw codec::Error(DurableReason::InvalidIndex, "checkpoint is not a private point");
        const auto image = c.snapshot.continuation().image;
        if (!directory.states().host_resident(image) &&
            std::find(out.images.begin(), out.images.end(), image) == out.images.end())
            out.images.push_back(image);
        for (std::uint16_t i = 0; i < directory.pool_count(); ++i) {
            const auto& prefix = c.snapshot.prefix(i);
            const auto& pool = directory.pool(i);
            auto remaining = prefix.frontier();
            for (unsigned j = 0; remaining; ++j) {
                const auto page = pool.histories().logical_page(prefix.history(), j);
                const auto columns = std::min<std::uint32_t>(remaining, kPagedKVPageSize);
                remaining -= columns;
                if (!pool.pages().host_covers(page, 0, columns) &&
                    missing_pages[i].insert(page.index).second)
                    out.pages[i].push_back(page);
            }
        }
    }
    out.demand.state_images = out.images.size();
    for (std::uint16_t i = 0; i < directory.pool_count(); ++i)
        out.demand.kv_pages[i] = out.pages[i].size();
    return out;
}

namespace {
DurableModelPolicy policy(const detail::SessionImpl& s) {
    const auto& c = s.definition->config();
    return {s.shape.max_context, s.definition->resources().text.public_token_count, c.text.eos,
            c.text.ple.has_value(), c.mtp, c.vision && s.definition->options().vision
                                              ? c.vision->spatial_merge_size : 0,
            s.plan.vision_max_features};
}

ContinuationMetadata metadata(const DurablePoint& p) {
    return {p.main_frontier, p.rope_delta, p.ple_raw_tail, p.mtp_frontier};
}

codec::StateRuns inspect(const detail::SessionImpl& s, const DurableCheckpointSet& set,
                         const DurableLimits& limits) {
    const auto& native = layout(s);
    codec::validate(set, native, limits);
    codec::validate_identities(set, prefix_domain(s.shape));
    codec::StateRuns out(set.states.size());
    std::vector<const DurablePoint*> owners(set.states.size());
    const auto model = policy(s);
    for (const auto& p : set.points) {
        validate_durable_metadata(p, set.identities.at(p.identity), model);
        auto& owner = owners.at(p.state);
        if (!owner) {
            owner = &p;
            out.at(p.state) = durable_state_runs(native, metadata(p));
        } else if (p.identity != owner->identity || p.main_frontier != owner->main_frontier) {
            throw codec::Error(DurableReason::InvalidIndex, "one State has divergent continuations");
        }
    }
    return out;
}

DurablePointRole wire_role(CheckpointRole role) {
    switch (role) {
    case CheckpointRole::Continuation: return DurablePointRole::Continuation;
    case CheckpointRole::InputReplay: return DurablePointRole::InputReplay;
    case CheckpointRole::LongAnchor: return DurablePointRole::LongAnchor;
    default: throw codec::Error(DurableReason::InvalidIndex, "checkpoint is not a private point");
    }
}

CheckpointRole native_role(DurablePointRole role) {
    switch (role) {
    case DurablePointRole::Continuation: return CheckpointRole::Continuation;
    case DurablePointRole::InputReplay: return CheckpointRole::InputReplay;
    case DurablePointRole::LongAnchor: return CheckpointRole::LongAnchor;
    }
    throw codec::Error(DurableReason::InvalidIndex, "unknown private checkpoint role");
}
} // namespace

struct CheckpointExport::Impl {
    Owner owner;
    std::vector<detail::Checkpoints::Lease> leases;
    std::optional<DurableIo> io;
    std::optional<codec::ExportPlan> plan;
};

Session::HostRequirement
Session::checkpoint_export_host_requirements(std::span<const CheckpointHandle> handles) const {
    (void)layout(*impl_);
    return detail::CheckpointHostCopy::quote(impl_->directory, impl_->checkpoints, handles).demand;
}

std::optional<context::ContextTransaction>
detail::CheckpointHostCopy::prepare(context::ContextDirectory& directory) const {
    if (demand.empty()) return {};
    for (std::uint16_t i = 0; i < directory.pool_count(); ++i) {
        const auto& store = directory.pool(i).pages();
        for (auto page : pages[i]) {
            // The ordinary backup borrows the full current physical page. If a writer or
            // an old Host reader still owns it, use the exporter's protected-prefix path.
            if (!store.can_pin_source(page) ||
                !store.device_covers(page, 0, store.required_columns(page)) ||
                (store.host_resident(page) && !store.can_drop_host_replica(page, 0)))
                return {};
        }
    }
    ContextDemand placement;
    auto targets = placement.add_host(demand);
    auto reserved = directory.try_reserve_optional(placement);
    if (!reserved) return {};
    auto migration = directory.begin_transaction();
    if (targets.state.valid()) {
        auto records = reserved->take(targets.state);
        for (auto image : images) {
            auto transfer = directory.states().reserve_device_to_host(image, records.split(1));
            if (!transfer) return {};
            migration.add_state_copy(std::move(*transfer), true);
        }
    }
    for (std::uint16_t i = 0; i < directory.pool_count(); ++i)
        if (!pages[i].empty())
            migration.add_backups(i, pages[i], reserved->take(targets.histories[i]), false);
    return migration;
}

runtime::ContextStart
Session::start_checkpoint_export_host_copy(std::span<const CheckpointHandle> handles, bool coordinator_export) {
    auto& s = *impl_;
    (void)layout(s);
    if (producer_busy(s)) return ContextStart::Deferred;
    const auto missing = detail::CheckpointHostCopy::quote(s.directory, s.checkpoints, handles);
    auto frame = s.executor->try_reserve(runtime::FrameKind::Context);
    if (!frame) return ContextStart::Deferred;
    auto migration = missing.prepare(s.directory);
    if (!migration) return ContextStart::Stale;
    if (conflicts_with_grant(s)) return ContextStart::Deferred;
    // submit_context carries queued residency releases on the copy's final frame.
    // Such a retirement is not solely the coordinator's work.
    detail::MaintenanceOperation action{.coordinator_export = coordinator_export && s.releases.empty()};
    action.checkpoint_sources.reserve(handles.size());
    for (auto h : handles) action.checkpoint_sources.push_back(s.checkpoints.lease(h));
    s.operation = std::make_unique<detail::ContextOperation>(std::move(*migration), std::move(action),
                                                             std::move(*frame));
    try { s.submit_context(); }
    catch (...) { s.cancel_operation(); throw; }
    return ContextStart::Started;
}

CheckpointExport::CheckpointExport(std::unique_ptr<Impl> p) : impl_(std::move(p)) {}
CheckpointExport::CheckpointExport(CheckpointExport&&) noexcept = default;
CheckpointExport::~CheckpointExport() { if (impl_) impl_->io->retire(); }
void CheckpointExport::cancel() noexcept { if (impl_) impl_->io->cancel(); }

DurableCheckpointStats CheckpointExport::write(ContinuationCheckpointWriter& writer) {
    auto& op = *impl_;
    auto running = op.io->start();
    auto result = op.plan->write(*op.io, writer, op.io->window());
    op.io->check();
    return result;
}

const DurableNativeLayout* Session::checkpoint_layout() const noexcept {
    return impl_->plan.checkpoint_layout.get();
}

CheckpointExport Session::prepare_checkpoint_export(std::span<const CheckpointHandle> handles,
                                                    const DurableLimits& limits,
                                                    context::ContextMemory preferred) {
    auto& s = *impl_;
    const auto& native = layout(s);
    if (handles.empty() || handles.size() > std::min(kDurableMaxPoints, limits.max_points))
        throw codec::Error(DurableReason::MetadataLimit, "invalid private checkpoint count");
    auto op = std::unique_ptr<CheckpointExport::Impl>(new CheckpointExport::Impl{Owner(impl_)});
    op->io.emplace(borrow(s, limits));
    std::vector<codec::SourcePoint> sources;
    op->leases.reserve(handles.size());
    sources.reserve(handles.size());
    for (const auto h : handles) {
        if (!s.checkpoints.valid(h))
            throw codec::Error(DurableReason::SessionNotIndexed, "private checkpoint retired");
        op->leases.push_back(s.checkpoints.lease(h));
        const auto& c = s.checkpoints.at(h);
        const auto& snapshot = c.snapshot;
        const auto& m = snapshot.continuation().metadata;
        const auto id = snapshot.input_prefix().id();
        if (s.prefixes.domain(id) != prefix_domain(s.shape))
            throw codec::Error(DurableReason::FingerprintMismatch, "checkpoint prefix domain mismatch");
        DurablePoint point{.role = wire_role(c.role),
                           .origin = c.origin == CheckpointOrigin::Semantic
                                         ? DurablePointOrigin::Semantic : DurablePointOrigin::Intermediate,
                           .main_frontier = m.main_frontier, .rope_delta = m.rope_delta,
                           .mtp_frontier = m.mtp_frontier, .ple_raw_tail = m.ple_raw_tail};
        sources.push_back({std::move(point), snapshot.continuation().image, id, snapshot.prefixes(),
                           durable_state_runs(native, m)});
    }
    op->plan.emplace(codec::prepare_export(s.directory, s.prefixes, native, sources, preferred, limits));
    if (conflicts_with_grant(s))
        throw codec::Error(DurableReason::TransactionBusy, "checkpoint conflicts with reserved KV growth");
    const auto& set = op->plan->set();
    const auto model = policy(s);
    for (const auto& point : set.points)
        validate_durable_metadata(point, set.identities.at(point.identity), model);
    return CheckpointExport(std::move(op));
}

void Session::validate_checkpoint_import(const DurableCheckpointSet& set,
                                         const ContinuationCheckpointReader& reader,
                                         const DurableLimits& limits) const {
    const auto runs = inspect(*impl_, set, limits);
    if (!limits.staging_bytes)
        throw codec::Error(DurableReason::StagingLimit, "empty checkpoint validation window");
    std::vector<std::byte> staging(std::min<std::uint64_t>(1U << 20, limits.staging_bytes));
    codec::validate_payloads(set, reader, layout(*impl_), runs, staging);
}

struct CheckpointImport::Impl {
    Owner owner;
    std::vector<DurableAdoption> adoption;
    std::vector<ContinuationMetadata> metadata;
    std::vector<detail::Checkpoint> records;
    std::optional<DurableIo> io;
    std::optional<codec::ImportPlan> plan;
    bool filled = false, staged = false;
    ~Impl() {
        for (const auto& p : adoption) owner.session->checkpoints.cancel(p.handle);
    }
};

CheckpointImport::CheckpointImport(std::unique_ptr<Impl> p) : impl_(std::move(p)) {}
CheckpointImport::CheckpointImport(CheckpointImport&&) noexcept = default;
CheckpointImport::~CheckpointImport() { abort(); }
void CheckpointImport::cancel() noexcept { if (impl_) impl_->io->cancel(); }
void CheckpointImport::abort() noexcept {
    if (impl_) impl_->io->retire();
    impl_.reset();
}

CheckpointImport Session::prepare_checkpoint_import(DurableCheckpointSet set,
                                                    const DurableLimits& limits) {
    auto& s = *impl_;
    auto runs = inspect(s, set, limits);
    auto op = std::unique_ptr<CheckpointImport::Impl>(new CheckpointImport::Impl{Owner(impl_)});
    op->io.emplace(borrow(s, limits));
    op->metadata.reserve(set.points.size());
    op->records.reserve(set.points.size());
    op->adoption.reserve(set.points.size());
    for (const auto& p : set.points) {
        auto h = s.checkpoints.reserve();
        if (!h) throw codec::Error(DurableReason::Capacity, "no provisional checkpoint slot");
        op->adoption.push_back({*h, p.role, p.origin, {}, {}, p.main_frontier});
        op->metadata.push_back(metadata(p));
    }
    op->plan.emplace(codec::prepare_import(s.directory, s.prefixes, prefix_domain(s.shape),
                                           std::move(set), layout(s), std::move(runs), limits));
    return CheckpointImport(std::move(op));
}

void CheckpointImport::fill(const ContinuationCheckpointReader& reader) {
    if (!impl_) throw std::logic_error("checkpoint import has been aborted");
    auto& op = *impl_;
    auto running = op.io->start();
    op.plan->fill(reader, *op.io, op.io->window(), op.io->stop_token());
    op.io->check();
    op.filled = true;
}

std::span<const DurableAdoption> CheckpointImport::stage() {
    if (!impl_ || !impl_->filled || impl_->staged)
        throw std::logic_error("checkpoint import is not ready to stage");
    auto& op = *impl_;
    op.io->check();
    auto native = op.plan->finish();
    if (native.size() != op.adoption.size()) throw std::logic_error("incomplete import");
    auto& states = op.owner.session->directory.states();
    for (std::size_t i = 0; i < native.size(); ++i) {
        auto& point = native[i];
        auto& item = op.adoption[i];
        item.prefix = point.identity.id();
        item.key = point.identity.key();
        op.records.push_back({detail::Snapshot(states, {point.image, op.metadata[i]},
                                               std::move(point.histories), std::move(point.identity)),
                              native_role(item.role), item.origin == DurablePointOrigin::Semantic
                                  ? CheckpointOrigin::Semantic : CheckpointOrigin::Intermediate});
    }
    op.staged = true;
    return op.adoption;
}

bool Session::commit_import(CheckpointImport& reservation) noexcept {
    auto* op = reservation.impl_.get();
    if (!op || !op->staged || op->owner.session != impl_ || impl_->checkpoint_cleanup_pending)
        return false;
    if (op->io->cancelled()) return false;
    static_assert(std::is_nothrow_move_constructible_v<detail::Checkpoint>);
    for (std::size_t i = 0; i < op->records.size(); ++i)
        impl_->checkpoints.publish(op->adoption[i].handle, std::move(op->records[i]));
    op->adoption.clear(); // published slots are no longer rollback destinations
    reservation.abort();
    return true;
}
} // namespace ninfer::models::qwen4
