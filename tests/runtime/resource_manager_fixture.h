#pragma once

#include "runtime/engine/context_cache/resource_manager.h"
#include "models/common/context/recovery.h"
#include "models/common/context/prefix.h"
#include "models/common/context/release_inventory.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <iostream>
#include <optional>
#include <random>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

namespace {

struct Usage {
    std::size_t device_bytes = 0, host_bytes = 0;
    std::vector<std::uint32_t> records;

    void merge(const Usage& other) {
        device_bytes += other.device_bytes;
        host_bytes += other.host_bytes;
        records.insert(records.end(), other.records.begin(), other.records.end());
    }

    void subtract(const Usage& other) {
        device_bytes -= other.device_bytes;
        host_bytes -= other.host_bytes;
        for (auto id : other.records) {
            const auto found = std::find(records.begin(), records.end(), id);
            require_record(found != records.end());
            records.erase(found);
        }
    }

    bool empty() const { return !device_bytes && !host_bytes && records.empty(); }
private:
    static void require_record(bool valid) {
        if (!valid) throw std::logic_error("fixture release inventory lost a record");
    }
};

struct Demand {
    std::size_t device_bytes = 0, host_bytes = 0;
    void add_host(std::size_t bytes) { host_bytes += bytes; }
};

struct Assessment {
    Demand demand;
    bool available = false, exceeds_capacity = false, pending_dependency = false;

    bool ready() const { return available; }

    bool feasible() const { return available; }

    bool requires_maintenance() const { return false; }

    bool waiting() const { return pending_dependency; }

    bool impossible() const { return exceeds_capacity; }
};

using Key         = std::vector<std::uint32_t>;
using Role        = ninfer::runtime::CheckpointRole;
using PlacementId = ninfer::runtime::PlacementId;

void require(bool condition, const char* message) {
    if (!condition) { throw std::runtime_error(message); }
}

struct Handle {
    std::uint32_t index;
    friend bool operator==(Handle, Handle) = default;
};

struct Base {
    struct Summary {
        std::uint32_t prompt_tokens;
        bool publish_continuation = true;
    };

    struct Advice {
        bool update_session_index = true;
        std::optional<std::uint64_t> session_key;
        std::optional<std::uint64_t> reuse_scope, shared_reuse_scope;
    };

    Key tokens;
    Advice advice;
    std::vector<std::uint32_t> captures;

    [[nodiscard]] Summary summary() const { return {static_cast<std::uint32_t>(tokens.size())}; }

    [[nodiscard]] const Advice& context_cache() const { return advice; }

    [[nodiscard]] std::optional<Key> prefix_key(std::uint32_t frontier) const {
        if (frontier > tokens.size()) { return std::nullopt; }
        return Key(tokens.begin(), tokens.begin() + frontier);
    }
};

struct ResumeState {
    Key tokens;
    std::optional<Handle> snapshot;

    [[nodiscard]] std::optional<Handle> snapshot_handle() const { return snapshot; }
};

struct Source {
    std::optional<Handle> checkpoint;
    PlacementId placement;
    std::uint32_t reused_tokens = 0;
    ninfer::runtime::PrefillWork remaining_work;
    std::vector<ninfer::runtime::ContextTransferRequirement> transfers;
    bool local_device   = false;
    bool consume_source = false;
    bool take_private   = false;
    std::vector<Handle> retired_points;
    std::vector<Handle> private_points;
};

// Concrete immutable contents and their Host aliases, without cache policy or an allocator.
// The production stores have separate tests for actual allocation and transfer lifetimes.
struct PrefixFixture {
    ninfer::models::context::MetadataBudget budget{64ULL << 20};
    ninfer::models::context::PrefixStore store{budget};
    std::map<Key, ninfer::models::context::PrefixRef> inputs;

    ninfer::runtime::PrefixId endpoint(const Key& tokens) {
        if (const auto it = inputs.find(tokens); it != inputs.end()) return it->second.id();
        const std::vector<ninfer::TokenId> ids(tokens.begin(), tokens.end());
        auto prefix =
            store.prepare(0, {.tokens = ninfer::models::context::TokenView(ids)}, ids.size());
        const auto id = prefix.id();
        inputs.emplace(tokens, std::move(prefix));
        return id;
    }
};

auto prefix_relations(std::span<const ninfer::runtime::PrefixId> ids) {
    if (ids.empty()) return std::vector<ninfer::runtime::PrefixRelation>{};
    const auto* store = static_cast<const ninfer::models::context::PrefixStore*>(ids.front().owner);
    return store->relations(ids);
}

bool prefix_precedes(ninfer::runtime::PrefixId a, std::uint32_t af, ninfer::runtime::PrefixId b,
                     std::uint32_t bf) {
    const auto* store = static_cast<const ninfer::models::context::PrefixStore*>(a.owner);
    return af <= bf && store && a.owner == b.owner && store->valid(a) && store->valid(b) &&
           store->is_prefix(a, b);
}

struct Program {
    struct Projection;
    Projection project_reclaim() const;
    using ContextDemand     = Demand;
    using ContextAssessment = Assessment;
    using ContextReleaseSet = Usage;
    using HostRequirement   = std::size_t;

    struct Content {
        Key tokens;
        std::vector<std::size_t> host_blocks;
        bool evictable           = true;
        bool alive               = true;
        bool device_state        = true;
        bool leased              = false;
        bool release_blocked     = false;
        bool demotion_blocked    = false;
        bool fork_device_copy    = false;
        std::uint32_t main_pages = 1;
        std::optional<std::uint32_t> demotion_page_limit;
        std::optional<std::size_t> demotion_bytes;
        Role role                                = Role::SharedPrefix;
        ninfer::runtime::CheckpointOrigin origin = ninfer::runtime::CheckpointOrigin::Semantic;
        ninfer::SharedCandidateEvidence evidence = ninfer::SharedCandidateEvidence::None;
        PlacementId placement;
        std::vector<unsigned> shared_pages;
    };

    struct HostBlock {
        std::size_t bytes;
        bool external_reference;
    };

    struct Metadata {
        std::uint32_t frontier;
        Role role;
        bool leased;
        ninfer::runtime::CheckpointOrigin origin = ninfer::runtime::CheckpointOrigin::Semantic;
        ninfer::SharedCandidateEvidence evidence = ninfer::SharedCandidateEvidence::None;
        PlacementId placement;
    };

    struct Summary {
        Key key;
        std::uint32_t frontier;
        bool fully_device;
        Usage evictable_resources;
        bool leased;
        Role role;
    };

    struct PhysicalUsage {
        Usage capacity;
        Usage occupied;
    };

    std::size_t host_capacity;
    std::vector<PlacementId> available_placements{{0}};
    std::vector<Content> contents;
    std::vector<HostBlock> blocks;
    std::vector<Handle> released;
    std::vector<Handle> demoted;
    std::size_t demotion_submissions = 0;
    std::size_t device_capacity      = 4096;
    std::size_t watermark_device_bytes = 0;
    bool proactive_demote_needed       = false;
    bool transfer_in_progress        = false;
    std::vector<Handle> placement_holders;
    std::uint64_t checkpoint_revision                = 1;
    std::uint64_t maintenance_bytes                  = 0;
    ninfer::runtime::ContextStart maintenance_result = ninfer::runtime::ContextStart::Stale;
    mutable ninfer::models::context::MetadataBudget metadata{16 * 1024 * 1024};
    mutable ninfer::models::context::RecoveryIndex<Handle> recovery_index{metadata};
    using ReleaseInventory = ninfer::models::context::ReleaseInventory<Usage, Handle>;
    mutable std::shared_ptr<const ReleaseInventory> last_inventory;
    mutable std::uint64_t score_queries = 0, scored_handles = 0;
    mutable std::uint64_t host_plan_builds = 0;
    mutable std::uint64_t rebuild_quotes   = 0;
    mutable std::uint64_t recovery_scans   = 0;
    mutable PrefixFixture prefixes;
    const Program* original = nullptr;

    ninfer::runtime::PrefixId checkpoint_prefix(Handle h) const {
        return original ? original->checkpoint_prefix(h) : prefixes.endpoint(contents.at(h.index).tokens);
    }

    auto matching_prefixes(const Base& base) const {
        std::vector<std::pair<std::size_t, ninfer::runtime::PrefixId>> matches;
        for (std::uint32_t i = 0; i < contents.size(); ++i) {
            const auto& c = contents[i];
            if (c.alive && c.tokens.size() <= base.tokens.size() &&
                std::equal(c.tokens.begin(), c.tokens.end(), base.tokens.begin()))
                matches.emplace_back(c.tokens.size(), checkpoint_prefix({i}));
        }
        std::stable_sort(matches.begin(), matches.end(),
                         [](const auto& a, const auto& b) { return a.first > b.first; });
        std::vector<ninfer::runtime::PrefixId> out;
        for (const auto& [size, id] : matches)
            if (std::find(out.begin(), out.end(), id) == out.end()) out.push_back(id);
        return out;
    }

    auto recovery_relations(std::span<const ninfer::runtime::PrefixId> ids) const {
        return prefix_relations(ids);
    }

    bool recovery_precedes(ninfer::runtime::PrefixId a, std::uint32_t af,
                           ninfer::runtime::PrefixId b, std::uint32_t bf) const {
        return prefix_precedes(a, af, b, bf);
    }

    using RecoveryAccount = ninfer::models::context::MetadataAccount;
    using RecoveryTopology =
        ninfer::models::context::RecoveryIndex<ninfer::runtime::RecoveryHandle>;
    using RecoveryPoint = ninfer::runtime::RecoveryPoint<Handle>;

    auto& recovery_budget() const { return metadata; }

    class ValueWork final : public ninfer::runtime::RecoveryWork {
    public:
        ValueWork(const Program& owner, std::uint32_t end) : program_(owner), frontier(end) {}

        ninfer::runtime::PrefillWork rebuild(std::uint32_t begin) const override {
            ++program_.rebuild_quotes;
            return ninfer::runtime::make_prefill_work(begin, frontier - begin, 0, 0, 1024);
        }
    private:
        const Program& program_;
        std::uint32_t frontier;
    };

    std::vector<RecoveryPoint> recovery_points(const Usage& removed             = {},
                                               std::span<const Handle> selected = {}) const {
        ++recovery_scans;
        std::vector<RecoveryPoint> result;
        for (std::uint32_t i = 0; i < contents.size(); ++i) {
            const Handle h{i};
            if (!valid_checkpoint(h)) continue;
            if (!selected.empty() &&
                std::find(selected.begin(), selected.end(), h) == selected.end())
                continue;
            auto value       = std::make_shared<ninfer::runtime::RecoveryDescription>();
            value->prefix    = checkpoint_prefix(h);
            value->frontier  = contents[i].tokens.size();
            value->work      = std::make_shared<ValueWork>(*this, value->frontier);
            value->placement = contents[i].placement;
            for (auto target : available_placements) {
                const auto source =
                    inspect_source(Base{contents[i].tokens}, h, false, {}, {}, target);
                if (!source) continue;
                auto transfers = source->transfers;
                if (std::find(removed.records.begin(), removed.records.end(), i) !=
                        removed.records.end() &&
                    contents[i].demotion_bytes && *contents[i].demotion_bytes)
                    transfers.push_back(
                        {.direction   = ninfer::runtime::ContextTransferDirection::HostToDevice,
                         .image_count = 1,
                         .work        = {*contents[i].demotion_bytes, 1}});
                value->restores.push_back({target, std::move(transfers)});
            }
            result.push_back({h, std::move(value)});
        }
        return result;
    }

    std::shared_ptr<const ninfer::runtime::RecoveryDescription> recovery_target(
        const Base& base, std::uint32_t frontier, PlacementId placement,
        ninfer::runtime::CaptureStorage = ninfer::runtime::CaptureStorage::Device) const {
        auto value    = std::make_shared<ninfer::runtime::RecoveryDescription>();
        value->prefix = prefixes.endpoint(Key(base.tokens.begin(), base.tokens.begin() + frontier));
        value->frontier  = frontier;
        value->work      = std::make_shared<ValueWork>(*this, frontier);
        value->placement = placement;
        value->restores.push_back({placement, {}});
        return value;
    }

    struct Recovery : ninfer::models::context::RecoveryEvaluation<Handle> {
        using Core = ninfer::models::context::RecoveryEvaluation<Handle>;
        const Program* program;

        Recovery(Core core, const Program& owner) : Core(std::move(core)), program(&owner) {}

        Recovery(Recovery&& other) noexcept
            : Core(std::move(other)), program(std::exchange(other.program, nullptr)) {}

        ~Recovery() {
            if (program) {
                program->score_queries += work().queries;
                program->scored_handles += work().removed_handles;
            }
        }
    };

    std::size_t host_block(std::size_t bytes, bool external_reference = false) {
        blocks.push_back({bytes, external_reference});
        return blocks.size() - 1;
    }

    Handle add(Key tokens, std::vector<std::size_t> host_blocks = {},
               Role role = Role::SharedPrefix, PlacementId placement = {}) {
        const Handle handle{static_cast<std::uint32_t>(contents.size())};
        contents.push_back({std::move(tokens), std::move(host_blocks)});
        ++checkpoint_revision;
        contents.back().role      = role;
        contents.back().placement = placement;
        require(physical_usage().occupied.host_bytes <= host_capacity,
                "fixture exceeded its physical Host capacity");
        return handle;
    }

    [[nodiscard]] std::span<const PlacementId> placements(const Base&) const {
        return available_placements;
    }

    [[nodiscard]] bool references(const Content& content, std::size_t block) const {
        return content.alive && std::find(content.host_blocks.begin(), content.host_blocks.end(),
                                          block) != content.host_blocks.end();
    }

    static std::size_t device_size(const Content& content) {
        return content.device_state + content.main_pages;
    }

    [[nodiscard]] Usage checkpoint_footprint(std::span<const Handle> handles) const {
        Usage result;
        std::vector<std::size_t> unique;
        for (const auto handle : handles) {
            const auto& content = contents.at(handle.index);
            require(content.alive, "cache queried a released checkpoint");
            result.device_bytes += device_size(content);
            for (const auto block : content.host_blocks) {
                if (std::find(unique.begin(), unique.end(), block) == unique.end()) {
                    unique.push_back(block);
                    result.host_bytes += blocks.at(block).bytes;
                }
            }
        }
        return result;
    }

    Assessment assess(Demand demand, const Usage& released = {}) const {
        const auto usage = physical_usage();
        return {demand,
                demand.device_bytes <=
                        device_capacity - usage.occupied.device_bytes + released.device_bytes &&
                    can_place_host(demand.host_bytes, released),
                demand.device_bytes > device_capacity || demand.host_bytes > host_capacity};
    }

    Assessment pressure(std::size_t device_bytes = 0, std::size_t host_bytes = 0) const {
        const auto usage = physical_usage();
        return assess(
            {device_bytes ? device_capacity - usage.occupied.device_bytes + device_bytes : 0,
             host_bytes ? host_capacity - usage.occupied.host_bytes + host_bytes : 0});
    }

    Demand host_demand(std::size_t bytes) const { return {.host_bytes = bytes}; }

    bool releases_metadata(const Usage&, const Assessment&) const { return false; }

    std::size_t released_bytes(const Usage& released, const Assessment& assessment) const {
        return (assessment.demand.device_bytes ? released.device_bytes : 0) +
               (assessment.demand.host_bytes ? released.host_bytes : 0);
    }

    std::size_t useful_release_bytes(const Usage& released, const Assessment& assessment) const {
        const auto usage    = physical_usage();
        const auto shortage = [](std::size_t requested, std::size_t free) {
            return requested > free ? requested - free : 0;
        };
        return std::min(released.device_bytes,
                        shortage(assessment.demand.device_bytes,
                                 device_capacity - usage.occupied.device_bytes)) +
               std::min(released.host_bytes, shortage(assessment.demand.host_bytes,
                                                      host_capacity - usage.occupied.host_bytes));
    }

    std::vector<std::uint64_t> release_limits(const Assessment& assessment) const {
        const auto usage = physical_usage();
        return {assessment.demand.device_bytes > device_capacity - usage.occupied.device_bytes
                    ? assessment.demand.device_bytes -
                          (device_capacity - usage.occupied.device_bytes)
                    : 0,
                assessment.demand.host_bytes > host_capacity - usage.occupied.host_bytes
                    ? assessment.demand.host_bytes - (host_capacity - usage.occupied.host_bytes)
                    : 0};
    }

    ninfer::runtime::ContextReleaseMeasure release_measure(const Usage& released,
                                                           const Assessment& assessment) const {
        return {{assessment.demand.device_bytes ? released.device_bytes : 0,
                 assessment.demand.host_bytes ? released.host_bytes : 0}};
    }

    std::vector<ninfer::runtime::ContextTransferRequirement>
    maintenance_work(const Assessment&) const {
        if (!maintenance_bytes) return {};
        return {{.direction = ninfer::runtime::ContextTransferDirection::DeviceToDevice,
                 .work      = {maintenance_bytes, 1}}};
    }

    ninfer::runtime::ContextStart start_maintenance(const Assessment&) {
        return maintenance_result;
    }

    std::size_t checkpoint_extent() const { return contents.size(); }

    std::uint64_t checkpoint_catalog_revision() const { return checkpoint_revision; }

    bool has_host_context() const noexcept { return host_capacity != 0; }

    bool checkpoint_state_on_device(Handle h) const noexcept {
        return valid_checkpoint(h) && contents[h.index].device_state;
    }

    std::optional<Demand> watermark_demand(const Assessment& assessment, std::uint32_t) const {
        if (!watermark_device_bytes || assessment.available || assessment.exceeds_capacity ||
            assessment.pending_dependency || !assessment.demand.device_bytes)
            return std::nullopt;
        const auto target =
            std::min(device_capacity, assessment.demand.device_bytes + watermark_device_bytes);
        if (target <= assessment.demand.device_bytes) return std::nullopt;
        Demand expanded       = assessment.demand;
        expanded.device_bytes = target;
        if (assess(expanded).impossible()) return std::nullopt;
        return expanded;
    }

    bool device_needs_proactive_demote() const noexcept { return proactive_demote_needed; }

    std::vector<ninfer::runtime::ContextTransferRequirement>
    checkpoint_restore_requirements(Handle h) const {
        return inspect_source(Base{contents[h.index].tokens}, h)->transfers;
    }

    [[nodiscard]] Metadata checkpoint_metadata(Handle handle) const {
        const auto& content = contents.at(handle.index);
        require(content.alive, "cache queried a released checkpoint");
        return {static_cast<std::uint32_t>(content.tokens.size()),
                content.role,
                content.leased,
                content.origin,
                content.evidence,
                content.placement};
    }

    [[nodiscard]] Summary checkpoint_summary(Handle handle) const {
        const auto& content = contents.at(handle.index);
        const auto usage    = checkpoint_footprint({&handle, 1});
        return {content.tokens,
                static_cast<std::uint32_t>(content.tokens.size()),
                content.host_blocks.empty(),
                content.evictable ? usage : Usage{},
                content.leased,
                content.role};
    }

    [[nodiscard]] Key checkpoint_key(Handle handle) const {
        const auto& content = contents.at(handle.index);
        require(content.alive, "invalid prefix identity read");
        return content.tokens;
    }

    [[nodiscard]] PhysicalUsage physical_usage() const {
        PhysicalUsage result{
            .capacity = {.device_bytes = device_capacity, .host_bytes = host_capacity}};
        std::vector<unsigned> shared;
        for (const auto& content : contents)
            if (content.alive) {
                result.occupied.device_bytes += device_size(content);
                for (auto page : content.shared_pages)
                    if (std::ranges::find(shared, page) == shared.end()) shared.push_back(page);
            }
        result.occupied.device_bytes += shared.size();
        for (std::size_t block = 0; block < blocks.size(); ++block) {
            if (blocks[block].external_reference ||
                std::any_of(contents.begin(), contents.end(),
                            [&](const auto& content) { return references(content, block); })) {
                result.occupied.host_bytes += blocks[block].bytes;
            }
        }
        return result;
    }

    [[nodiscard]] std::size_t host_bytes_released(std::span<const Handle> victims) const {
        std::size_t bytes = 0;
        for (std::size_t block = 0; block < blocks.size(); ++block) {
            if (blocks[block].external_reference) { continue; }
            bool referenced = false;
            bool survives   = false;
            for (std::uint32_t index = 0; index < contents.size(); ++index) {
                if (!references(contents[index], block)) { continue; }
                referenced = true;
                if (!contents[index].evictable ||
                    std::find(victims.begin(), victims.end(), Handle{index}) == victims.end()) {
                    survives = true;
                }
            }
            if (referenced && !survives) { bytes += blocks[block].bytes; }
        }
        return bytes;
    }

    [[nodiscard]] bool valid_checkpoint(Handle handle) const {
        return handle.index < contents.size() && contents[handle.index].alive;
    }

    bool release_checkpoint(Handle handle) {
        auto& content = contents.at(handle.index);
        if (!content.alive || !content.evictable || content.release_blocked) { return false; }
        content.alive = false;
        ++checkpoint_revision;
        released.push_back(handle);
        return true;
    }

    [[nodiscard]] std::optional<Source>
    inspect_source(const Base& base, std::optional<Handle> handle, bool consume = false,
                   std::span<const Handle> carried = {}, std::span<const Handle> retired = {},
                   PlacementId target = {}, const ResumeState* resume = nullptr) const {
        if (std::find(available_placements.begin(), available_placements.end(), target) ==
            available_placements.end()) {
            return std::nullopt;
        }
        const auto& tokens = resume ? resume->tokens : base.tokens;
        Source source{.checkpoint = handle, .placement = target};
        source.consume_source = consume;
        source.take_private   = consume;
        source.retired_points.assign(retired.begin(), retired.end());
        for (const auto point : carried) {
            if (!handle || !valid_checkpoint(point)) { continue; }
            const auto& content = contents.at(point.index);
            if (content.role != Role::Continuation &&
                content.tokens.size() <= contents.at(handle->index).tokens.size()) {
                source.private_points.push_back(point);
            }
        }
        if (handle) {
            const auto summary = checkpoint_summary(*handle);
            if (summary.frontier > tokens.size() ||
                !std::equal(summary.key.begin(), summary.key.end(), tokens.begin())) {
                return std::nullopt;
            }
            source.reused_tokens = summary.frontier;
            const auto& content  = contents.at(handle->index);
            source.local_device  = content.placement == target && content.host_blocks.empty();
            const auto footprint = checkpoint_footprint({&*handle, 1});
            if (footprint.host_bytes) {
                source.transfers.push_back({
                    .direction = ninfer::runtime::ContextTransferDirection::HostToDevice,
                    .work      = {.payload_bytes = footprint.host_bytes},
                });
            }
            if (source.local_device && content.fork_device_copy) {
                source.transfers.push_back({
                    .direction = ninfer::runtime::ContextTransferDirection::DeviceToDevice,
                    .work      = {.payload_bytes = footprint.device_bytes},
                });
            }
        }
        source.remaining_work.tokens = tokens.size() - source.reused_tokens;
        return source;
    }

    [[nodiscard]] bool has_context_operation() const { return transfer_in_progress; }

    bool release_redundant_host(std::span<const Handle>) { return false; }

    struct Demotion {
        Handle handle;
        std::size_t host_bytes;
        std::vector<Handle> sources;
        Usage released;
        std::vector<std::pair<Handle, std::uint32_t>> main_parts;
        std::vector<std::pair<Handle, std::size_t>> state_parts;
    };

    struct Release {
        std::vector<Handle> sources;
        Usage released;
    };

    struct ReclaimPlan {
        std::vector<Demotion> demotions;
        std::vector<Release> releases;
        std::shared_ptr<const ReleaseInventory> inventory;
    };

    [[nodiscard]] ReclaimPlan plan_reclaim(std::span<const Handle> allowed,
                                           std::span<const Handle> excluded, Demand demand) const {
        auto releases = plan_releases(allowed, excluded, demand);
        return {demotion_options(allowed, excluded, demand), std::move(releases.releases),
                std::move(releases.inventory)};
    }

    [[nodiscard]] std::vector<Demotion> demotion_options(std::span<const Handle> allowed,
                                                         std::span<const Handle> excluded,
                                                         Demand demand) const {
        std::vector<Demotion> result;
        if (demand.host_bytes && !demand.device_bytes) return result;
        for (const auto handle : allowed) {
            const auto& content = contents.at(handle.index);
            if (!content.alive || !content.evictable || content.leased || !content.demotion_bytes ||
                std::find(excluded.begin(), excluded.end(), handle) != excluded.end())
                continue;
            auto pages =
                content.device_state
                    ? 0
                    : std::min(content.main_pages,
                               content.demotion_page_limit.value_or(content.main_pages));
            if (pages && demand.device_bytes) {
                const auto free = device_capacity - physical_usage().occupied.device_bytes;
                if (demand.device_bytes > free)
                    pages = std::min<std::size_t>(pages, demand.device_bytes - free);
            }
            const auto bytes = content.device_state ? 1 : pages;
            if (!bytes) continue;
            result.push_back({handle,
                              *content.demotion_bytes * bytes,
                              {handle},
                              {.device_bytes = bytes, .records = {handle.index}},
                              pages ? std::vector<std::pair<Handle, std::uint32_t>>{{handle, pages}}
                                    : std::vector<std::pair<Handle, std::uint32_t>>{}});
        }
        return result;
    }

    [[nodiscard]] ninfer::models::context::ReleasePlan<Release, Usage, Handle>
    plan_releases(std::span<const Handle> allowed, std::span<const Handle> excluded,
                  Demand demand) const {
        host_plan_builds += demand.host_bytes != 0;
        const auto eligible = [&](Handle handle) {
            const auto& content = contents.at(handle.index);
            return content.alive && content.evictable && !content.leased &&
                   !content.release_blocked &&
                   std::find(allowed.begin(), allowed.end(), handle) != allowed.end() &&
                   std::find(excluded.begin(), excluded.end(), handle) == excluded.end();
        };
        auto inventory = std::make_shared<ninfer::models::context::ReleaseInventory<Usage, Handle>>(
            contents.size());
        for (std::uint32_t i = 0; i < contents.size(); ++i)
            if (contents[i].alive) inventory->include({i});
        for (std::uint32_t i = 0; i < contents.size(); ++i) {
            const auto& content = contents[i];
            if (eligible({i}))
                inventory->add({Handle{i}}, {.device_bytes = device_size(content), .records = {i}});
        }
        for (std::size_t block = 0; block < blocks.size(); ++block) {
            if (blocks[block].external_reference) continue;
            std::vector<Handle> holders;
            for (std::uint32_t i = 0; i < contents.size(); ++i)
                if (references(contents[i], block)) holders.push_back({i});
            if (!holders.empty() && std::all_of(holders.begin(), holders.end(), eligible))
                inventory->add(std::move(holders), {.host_bytes = blocks[block].bytes});
        }
        ninfer::models::context::ReleasePlan<Release, Usage, Handle> result{{}, inventory};
        const auto append = [&](std::vector<Handle> sources) {
            if (sources.empty() || !std::all_of(sources.begin(), sources.end(), eligible)) {
                return;
            }
            Usage released;
            for (const auto handle : sources) {
                const auto& content = contents.at(handle.index);
                released.device_bytes += device_size(content);
                released.records.push_back(handle.index);
            }
            released.host_bytes = host_bytes_released(sources);
            if (std::none_of(result.releases.begin(), result.releases.end(),
                             [&](const auto& action) { return action.sources == sources; })) {
                result.releases.push_back({std::move(sources), released});
            }
        };
        for (const auto handle : allowed) { append({handle}); }
        std::map<unsigned, std::vector<Handle>> shared;
        for (std::uint32_t i = 0; i < contents.size(); ++i)
            if (contents[i].alive)
                for (auto page : contents[i].shared_pages) shared[page].push_back({i});
        for (const auto& [page, holders] : shared)
            if (std::ranges::all_of(holders, eligible)) {
                inventory->add(holders, {.device_bytes = 1});
                append(holders);
            }
        if (demand.host_bytes) {
            for (std::size_t block = 0; block < blocks.size(); ++block) {
                std::vector<Handle> sources;
                for (std::uint32_t i = 0; i < contents.size(); ++i) {
                    if (references(contents[i], block)) { sources.push_back({i}); }
                }
                append(std::move(sources));
            }
        }
        last_inventory = inventory;
        return result;
    }

    [[nodiscard]] bool prefix(Handle earlier, Handle later) const {
        const auto& a = contents.at(earlier.index).tokens;
        const auto& b = contents.at(later.index).tokens;
        return a.size() <= b.size() && std::equal(a.begin(), a.end(), b.begin());
    }

    [[nodiscard]] auto evaluate_recovery(std::span<const Handle> advertised) const {
        struct View {
            const Program& program;

            const std::uint64_t& revision() const { return program.checkpoint_revision; }

            std::size_t capacity() const { return program.contents.size(); }

            Handle handle(std::uint32_t index) const { return {index}; }

            bool valid(Handle h) const { return program.valid_checkpoint(h); }

            std::uint32_t frontier(Handle h) const {
                return program.contents[h.index].tokens.size();
            }

            auto relations() const {
                std::vector<ninfer::runtime::PrefixId> ids(capacity());
                for (std::uint32_t i = 0; i < capacity(); ++i)
                    if (valid(handle(i))) ids[i] = program.checkpoint_prefix(handle(i));
                return program.prefixes.store.relations(ids);
            }
        };

        recovery_index.synchronize(View{*this});
        return Recovery(recovery_index.evaluate(advertised), *this);
    }

    [[nodiscard]] std::uint32_t checkpoint_recovery_frontier(Handle retained, const Base& base,
                                                             std::uint32_t target) const {
        const auto& tokens = contents.at(retained.index).tokens;
        return tokens.size() <= target && base.prefix_key(tokens.size()) == tokens
                   ? static_cast<std::uint32_t>(tokens.size())
                   : 0;
    }

    std::size_t demotion_host_requirements(const Demotion& plan) const { return plan.host_bytes; }

    Demotion combine_demotions(std::span<const Demotion> quotes) const {
        Demotion result{};
        for (const auto& quote : quotes) {
            result.host_bytes += quote.host_bytes;
            result.released.merge(quote.released);
            for (const auto handle : quote.sources)
                if (std::find(result.sources.begin(), result.sources.end(), handle) ==
                    result.sources.end())
                    result.sources.push_back(handle);
            result.main_parts.insert(result.main_parts.end(), quote.main_parts.begin(),
                                     quote.main_parts.end());
            result.state_parts.insert(result.state_parts.end(), quote.state_parts.begin(),
                                      quote.state_parts.end());
            if (quote.main_parts.empty() && quote.state_parts.empty())
                result.state_parts.emplace_back(quote.handle, quote.host_bytes);
        }
        return result;
    }

    std::size_t host_write_bytes(std::size_t bytes) const { return bytes; }

    bool can_place_host(std::size_t bytes) const {
        const auto usage = physical_usage();
        if (bytes && std::any_of(placement_holders.begin(), placement_holders.end(),
                                 [&](auto h) { return valid_checkpoint(h); }))
            return false;
        return bytes <= usage.capacity.host_bytes - usage.occupied.host_bytes;
    }

    bool can_place_host(std::size_t bytes, const Usage& released) const {
        const auto usage = physical_usage();
        for (const auto h : placement_holders) {
            if (!bytes || !valid_checkpoint(h)) continue;
            if (std::find(released.records.begin(), released.records.end(), h.index) ==
                released.records.end())
                return false;
        }
        return bytes <= usage.capacity.host_bytes - usage.occupied.host_bytes + released.host_bytes;
    }

    std::vector<ninfer::runtime::ContextTransferRequirement>
    demotion_work(const Demotion& plan, const Usage& = {}) const {
        if (!plan.host_bytes) return {};
        return {{.direction   = ninfer::runtime::ContextTransferDirection::DeviceToHost,
                 .image_count = 1,
                 .work        = {plan.host_bytes, 1}}};
    }

    ninfer::runtime::ContextStart start_demote(const Demotion& plan,
                                               std::span<const Handle> victims) {
        using ninfer::runtime::ContextStart;
        if (std::any_of(plan.sources.begin(), plan.sources.end(),
                        [&](auto handle) { return contents.at(handle.index).demotion_blocked; }))
            return ContextStart::Deferred;
        Usage released{.host_bytes = host_bytes_released(victims)};
        for (const auto victim : victims) released.records.push_back(victim.index);
        if (!can_place_host(plan.host_bytes, released)) return ContextStart::Stale;
        for (const auto victim : victims)
            require(release_checkpoint(victim), "prepared Host victim was not releasable");
        ++demotion_submissions;
        if (!plan.main_parts.empty() || !plan.state_parts.empty()) {
            for (const auto& [handle, pages] : plan.main_parts) {
                auto& content    = contents.at(handle.index);
                const auto bytes = *content.demotion_bytes * pages;
                if (bytes) { content.host_blocks.push_back(host_block(bytes)); }
                content.main_pages -= pages;
                demoted.push_back(handle);
            }
            for (const auto& [handle, bytes] : plan.state_parts) {
                auto& content = contents.at(handle.index);
                if (bytes) content.host_blocks.push_back(host_block(bytes));
                content.device_state = false;
                demoted.push_back(handle);
            }
        } else {
            auto& content = contents.at(plan.handle.index);
            if (plan.host_bytes) { content.host_blocks.push_back(host_block(plan.host_bytes)); }
            if (plan.released.device_bytes) { content.device_state = false; }
            demoted.push_back(plan.handle);
        }
        return ContextStart::Started;
    }
};

struct Program::Projection : Program {
    explicit Projection(const Program& p) : Program{.host_capacity = p.host_capacity} {
        contents = p.contents;
        blocks = p.blocks;
        device_capacity = p.device_capacity;
        watermark_device_bytes = p.watermark_device_bytes;
        placement_holders = p.placement_holders;
        available_placements = p.available_placements;
        original = &p;
    }
    void project_demotion(const Demotion& move, std::span<const Handle> victims, const Usage&) {
        require(start_demote(move, victims) == ninfer::runtime::ContextStart::Started,
                "projected fixture lost its quoted Host destinations");
    }
};
inline Program::Projection Program::project_reclaim() const { return Projection(*this); }

struct Model {
    using Session          = ::Program;
    using ResumeState      = ::ResumeState;
    using RequestBasePlan  = Base;
    using CheckpointHandle = Handle;
    using SourceCandidate  = Source;
    using CacheSessionKey  = std::uint64_t;
};

struct Fixture {
    using Cache = ninfer::runtime::ResourceManager<Model>;
    using Token = Cache::OwnerToken;
    Program program;
    Cache cache;
    std::uint64_t next_order = 0;

    explicit Fixture(std::size_t capacity)
        : program{.host_capacity = capacity},
          cache(true, {.prefill = {.token_ns_q32 = ninfer::runtime::kContextCostQ32One}}) {}

    Cache::SourceChoice source(const Base& base, std::optional<Handle> desired,
                               std::optional<Token> resume = {}) {
        auto choices     = cache.candidates(program, base, UINT32_MAX, resume);
        const auto found = std::find_if(choices.begin(), choices.end(), [&](const auto& choice) {
            return choice.source.checkpoint == desired;
        });
        require(found != choices.end(), "requested fixture source is not a legal candidate");
        return *found;
    }

    Token begin(const Base& base, std::optional<Handle> desired = {},
                std::span<const Handle> carried = {}, std::optional<Token> resume = {}) {
        return cache.adopt(program, source(base, desired, resume), base, ++next_order,
                           resume.has_value(), carried);
    }

    Token publish(Handle handle, std::optional<std::uint64_t> session = {}) {
        const Base base{.tokens = program.contents[handle.index].tokens,
                        .advice = {.session_key = session}};
        const auto token = begin(base);
        cache.publish(program, token, handle);
        cache.finish(program, token, base, next_order);
        return token;
    }

    void use_shared(Handle handle) {
        const Base base{.tokens = program.contents[handle.index].tokens};
        const auto token = begin(base, handle);
        cache.abandon(program, token);
    }
};

} // namespace
