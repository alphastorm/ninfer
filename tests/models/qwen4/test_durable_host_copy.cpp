#include "models/qwen4/session/internal.h"

#include <array>
#include <iostream>

namespace {
using namespace ninfer;
namespace ctx = models::context;
namespace q4 = models::qwen4;
void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
void retire(ctx::ContextTransaction& tx) {
    tx.prepare_actions(); tx.mark_submitted(); tx.mark_completed(); tx.publish();
}

void test() {
    ctx::ContextDirectory d({.ranks = {{0, 128 << 10, 128 << 10}},
        .state = {16, {{0, {{0, 256, 16}}}}},
        .pools = {{0, 16, 16, 4, 1, {{0, {1024, 16}}}}}, .metadata_budget_bytes = 4 << 20});
    ctx::PrefixStore identities(d.metadata_budget());
    q4::detail::Checkpoints checkpoints(8, d.metadata_budget());
    auto& h = d.pool(0).histories();
    const auto extend = [&](const ctx::HistoryPrefix* source, unsigned from, unsigned to) {
        ctx::ContextDemand demand;
        auto target = demand.add_history(0, h.binding_demand(source, from, to));
        auto grant = d.reserve(demand);
        auto bind = d.begin_transaction();
        bind.add_binding(0, h.prepare_binding(source, from, to, 0, grant.reservation->take(target)));
        retire(bind);
        auto owner = bind.binding(0)->commit();
        auto write = d.begin_transaction();
        h.prepare_write(owner, from, to, write);
        retire(write);
        h.commit_frontier(owner.handle(), to);
        return owner;
    };
    auto owner = extend(nullptr, 0, 65);
    std::array<int, 70> tokens{};
    auto point = [&](unsigned frontier, runtime::CheckpointRole role) {
        auto state = *d.states().reserve_destination();
        d.states().complete_initialization(state);
        d.states().freeze(state);
        std::vector<ctx::HistoryPrefix> prefixes;
        prefixes.push_back(h.retain_prefix(owner.handle(), frontier));
        ctx::InputIdentityView input{ctx::TokenView(tokens)};
        auto identity = identities.prepare(1, input, frontier);
        return checkpoints.reserve_owned().publish({{d.states(), {state, {.main_frontier = frontier}},
                                                     std::move(prefixes), std::move(identity)}, role});
    };
    const auto anchor = point(1, runtime::CheckpointRole::InputReplay);
    const auto end = point(65, runtime::CheckpointRole::Continuation);
    const auto alias = checkpoints.reserve_owned().publish(checkpoints.at(anchor));
    const std::array all{anchor, alias, end};
    const auto quote = [&](std::span<const q4::CheckpointHandle> selected) {
        return q4::detail::CheckpointHostCopy::quote(d, checkpoints, selected);
    };
    require(quote(all).demand.state_images == 2 && quote(all).demand.kv_pages.at(0) == 2,
            "shared State or shared partial page charged more than once");
    require(!quote(all).prepare(d), "promotion raced a live page writer");
    owner.reset();
    auto first = quote({&anchor, 1});
    require(first.demand.state_images == 1 && first.demand.kv_pages.at(0) == 1,
            "anchor inherited a later endpoint's page demand");
    auto pending = first.prepare(d);
    require(pending.has_value(), "could not reserve first promotion");
    pending.reset();
    require(quote({&anchor, 1}).demand.state_images == 1 &&
            !d.records().pool({0, ctx::ContextMemory::Host}).usage().live_bytes,
            "aborted promotion lost its deficit or leaked destinations");
    auto retry = first.prepare(d);
    require(retry.has_value(), "aborted promotion prevented retry");
    retire(*retry);
    retry.reset();
    require(quote({&alias, 1}).demand.empty(), "promoted physical alias was charged again");
    auto tail = quote(all);
    require(tail.demand.state_images == 1 && tail.demand.kv_pages.at(0) == 1,
            "promoting an anchor licensed the whole endpoint");
    auto rest = tail.prepare(d);
    require(rest.has_value(), "could not reserve remaining prefix");
    retire(*rest);
    require(quote(all).demand.empty(), "covered records still require Host placement");
    require(d.states().device_resident(tail.images.front()) &&
            d.pool(0).pages().device_resident(tail.pages[0].front()),
            "copy-only promotion removed its Device source");

    const auto page = tail.pages[0].front();
    owner = extend(&checkpoints.at(end).snapshot.prefix(0), 65, 70);
    const auto longer = point(70, runtime::CheckpointRole::Continuation);
    owner.reset();
    auto refresh = quote({&longer, 1});
    require(quote({&end, 1}).demand.empty() && refresh.pages[0] == std::vector{page},
            "a short Host replica must satisfy the older prefix, not its extension");
    {
        auto borrowed = d.pool(0).pages().read_host(page, 0, 1);
        require(!refresh.prepare(d), "replaced a short Host replica borrowed by another reader");
    }
    auto update = refresh.prepare(d);
    require(update.has_value(), "short Host replica could not be refreshed after retirement");
    retire(*update);
    require(quote({&longer, 1}).demand.empty(), "retired backup did not cover the longer prefix");
}
} // namespace

int main() {
    try { test(); return 0; }
    catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
