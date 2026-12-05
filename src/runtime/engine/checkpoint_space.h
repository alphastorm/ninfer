#pragma once

#include "models/common/context/durable_codec.h"
#include "runtime/engine/context_cache/resource_manager.h"

namespace ninfer::runtime {

// All selection uses ResourceManager's physical inventory and rights. The one candidate
// closure is frozen before the off-worker proof; a newly affordable/cheaper/different plan
// is never substituted under its guards.
template<class Core, class Manager, class Demand, class Protect>
void checkpoint_space(Core& core, Manager& manager, typename Manager::Session& session,
                      const CheckpointGate& target, bool prove_named, const DurableLimits& limits,
                      Demand demand, Protect protect, DurableExportResult& receipt) {
    using Call = typename Core::CheckpointCall;
    using Error = models::context::durable::Error;
    using Reason = DurableReason;
    auto& metrics = receipt.reclaim;
    typename Manager::SpaceQuote quote;
    const auto shortage = [&](const auto& write) {
        if (write.empty()) return DurableHostShortage::None;
        const auto assessment = session.assess(session.host_demand(write));
        if (assessment.ready()) return DurableHostShortage::None;
        if (assessment.waiting()) return DurableHostShortage::Busy;
        const auto usage = session.physical_usage();
        const auto pool = std::ranges::find(usage.pools, ContextMemoryDomain::Host, &ContextPoolUsage::domain);
        if (pool == usage.pools.end() || !pool->capacity_bytes) return DurableHostShortage::NoHostArena;
        if (assessment.requires_maintenance() ||
            session.host_write_bytes(write) <= pool->assigned_free_bytes + pool->unassigned_free_bytes)
            return DurableHostShortage::HostContiguity;
        return DurableHostShortage::HostCapacity;
    };
    auto* verifier = core.pressure_view();
    if (!core.checkpoint_call(Call::Prepare, [&] {
            auto points = protect();
            auto write = demand(points);
            metrics.host_shortage = shortage(write);
            if (metrics.host_shortage == DurableHostShortage::None ||
                metrics.host_shortage == DurableHostShortage::NoHostArena ||
                metrics.host_shortage == DurableHostShortage::Busy) return;
            const auto original = metrics.host_shortage;
            metrics.considered = true;
            if (auto released = session.release_redundant_host(points)) {
                metrics.reclaimed_host_bytes += released;
                metrics.host_shortage = shortage(write);
            }
            if (original == DurableHostShortage::HostCapacity &&
                metrics.host_shortage == DurableHostShortage::HostCapacity)
                quote = manager.quote_space(session, write, points, target, prove_named && verifier);
        })) throw Error(core.checkpoint_refusal(), "checkpoint space boundary unavailable");
    if (quote.handles.empty()) return;
    std::vector<std::unique_ptr<ReclaimableSessionProof>> proofs;
    if (!quote.names.empty()) {
        if (!verifier || !verifier->prove(quote.names, limits, proofs)) {
            ++metrics.reclaim_declined;
            // A stale named victim cannot authorize deletion. Try the same physical
            // planner with *all* named sources protected; never turn a proof miss into loss.
            proofs.clear();
            prove_named = false;
            if (!core.checkpoint_call(Call::Prepare, [&] {
                    auto points = protect();
                    auto write = demand(points);
                    quote = shortage(write) == DurableHostShortage::HostCapacity ?
                        manager.quote_space(session, write, points, target, false) : typename Manager::SpaceQuote{};
                })) throw Error(core.checkpoint_refusal(), "checkpoint replan boundary unavailable");
            if (quote.handles.empty()) return;
        }
        receipt.proof_pins.reserve(proofs.size());
        for (auto& proof : proofs) receipt.proof_pins.push_back(proof->reader());
    }
    std::vector<CurrentGenerationGuard> guards;
    guards.reserve(proofs.size());
    if (!core.checkpoint_call(Call::Prepare, [&] {
            auto points = protect();
            const auto write = demand(points);
            if (shortage(write) != DurableHostShortage::HostCapacity ||
                manager.quote_space(session, write, points, target, prove_named && verifier) != quote) {
                ++metrics.reclaim_declined;
                return;
            }
            for (const auto& proof : proofs) {
                auto guard = proof->try_guard_current();
                if (!guard) { ++metrics.reclaim_declined; guards.clear(); return; }
                guards.push_back(std::move(guard));
            }
            const auto occupied = [&] {
                const auto usage = session.physical_usage();
                const auto pool = std::ranges::find(usage.pools, ContextMemoryDomain::Host, &ContextPoolUsage::domain);
                return pool == usage.pools.end() ? 0ULL : static_cast<unsigned long long>(pool->live_bytes);
            };
            const auto before = occupied();
            for (auto h : quote.handles)
                if (!manager.erase_permitted(session, h, {ReclaimPurpose::OptionalWrite}))
                    throw std::logic_error("checkpoint space plan changed inside worker turn");
            guards.clear();
            const auto after = occupied();
            if (after < before) metrics.reclaimed_host_bytes += before - after;
            metrics.reclaimed_owners = quote.names.size();
            metrics.reclaimed_cache_steps = quote.handles.size();
            metrics.host_shortage = shortage(write);
        })) throw Error(core.checkpoint_refusal(), "checkpoint reclaim boundary unavailable");
}

} // namespace ninfer::runtime
