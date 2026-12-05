#include "models/qwen4/session/internal.h"
#include "models/common/vision/window.h"

#include "models/common/context/physical_reclaim.h"
#include "models/common/context/recovery_store.h"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace ninfer::models::qwen4 {

struct ReclaimProjection::State {
    explicit State(const context::RecordDomains& base) : records(base) {}
    context::RecordDomains::Projection records;
    std::vector<CheckpointHandle> retired;
    std::array<std::vector<const context::HistoryPrefix*>, 2> retired_prefixes;
    ContextReleaseSet logical, moved, dropped_host;
    // Original Device record -> newly materialized Host record (if it needed a copy).
    std::map<std::pair<std::uint32_t, std::uint32_t>, context::RecordRelease> destinations;
    static auto key(context::RecordRelease r) { return std::pair{r.allocation.pool_id, r.allocation.index}; }

    context::PhysicalReclaim facts(const detail::SessionImpl& s,
        std::span<const context::ReclaimPool> pools, std::span<const CheckpointHandle> allowed,
        std::span<const CheckpointHandle> excluded) const {
        // Include the already-paid holders when asking Native about last references;
        // then partition the surviving physical objects by their *remaining* holders.
        std::vector<CheckpointHandle> all(allowed.begin(), allowed.end());
        all.insert(all.end(), retired.begin(), retired.end());
        context::PhysicalReclaim facts(s.checkpoints, s.directory, pools, all, excluded);
        if (retired.empty() && moved.empty() && dropped_host.empty()) return facts;
        auto inventory = std::make_shared<context::ReleaseInventory<ContextReleaseSet>>(s.checkpoints.size());
        std::map<std::vector<std::uint32_t>, context::PhysicalReclaim::Group> groups;
        for (auto& group : facts.groups) {
            std::erase_if(group.sources, [&](auto h) { return std::ranges::find(retired, h) != retired.end(); });
            if (group.sources.empty()) continue;
            std::vector<std::uint32_t> ids;
            for (auto h : group.sources) {
                inventory->include(h);
                ids.push_back(h.index);
            }
            auto& live = groups[ids];
            if (live.sources.empty()) {
                live.sources = group.sources;
                live.pages.resize(pools.size());
            }
            for (auto image : group.states)
                if (std::ranges::find(moved.states, image) == moved.states.end()) live.states.push_back(image);
            for (std::size_t i = 0; i < pools.size(); ++i)
                for (auto page : group.pages[i])
                    if (std::ranges::find(moved.pages, page.handle) == moved.pages.end())
                        live.pages[i].push_back(page);
            auto& rr = group.released.records;
            std::erase_if(rr, [&](auto& r) {
                if (records.pool(r.domain).valid(r.allocation)) return false;
                if (auto it = destinations.find(key(r)); it != destinations.end()) {
                    r = it->second;
                    return false;
                }
                return true;
            });
            live.released.append(group.released);
        }
        facts.groups.clear();
        for (auto& [ids, group] : groups) {
            for (auto& pages : group.pages)
                std::stable_sort(pages.begin(), pages.end(),
                                 [](auto a, auto b) { return a.position > b.position; });
            group.released.normalize();
            inventory->add(group.sources, group.released);
            facts.groups.push_back(std::move(group));
        }
        facts.inventory = std::move(inventory);
        return facts;
    }
};
} // namespace ninfer::models::qwen4

namespace ninfer::models::qwen4::detail {
namespace {

template <class T>
void append_unique(std::vector<T>& values, const T& value) {
    if (std::find(values.begin(), values.end(), value) == values.end()) values.push_back(value);
}

bool has_host(const SessionImpl& session) {
    const auto ranks = session.directory.records().ranks();
    return std::any_of(ranks.begin(), ranks.end(),
                       [](const auto& rank) { return rank.host_bytes; });
}

std::vector<context::ReclaimPool> reclaim_pools(const SessionImpl& session) {
    std::vector<context::ReclaimPool> pools;
    pools.reserve(session.directory.pool_count());
    for (std::uint16_t i = 0; i < session.directory.pool_count(); ++i) {
        const auto& pool = session.directory.pool(i);
        pools.push_back({&pool.histories(), &pool.pages()});
    }
    return pools;
}

context::PhysicalReclaim physical_facts(const SessionImpl& session,
                                        std::span<const CheckpointHandle> allowed,
                                        std::span<const CheckpointHandle> excluded = {}) {
    const auto pools = reclaim_pools(session);
    return {session.checkpoints, session.directory, pools, allowed, excluded};
}

void seal(Demotion& plan, const std::array<std::vector<std::uint32_t>, 2>* positions = nullptr) {
    const auto& session = *plan.owner;
    for (const auto image : plan.images) {
        plan.image_epochs.push_back(session.directory.states().content_epoch(image));
    }
    for (std::uint16_t pool = 0; pool < session.directory.pool_count(); ++pool) {
        const auto& pages = session.directory.pool(pool).pages();
        for (std::size_t i = 0; i < plan.pages[pool].size(); ++i) {
            const auto page = plan.pages[pool][i];
            const auto pos =
                positions && i < (*positions)[pool].size() ? (*positions)[pool][i] : UINT32_MAX;
            plan.page_versions[pool].push_back(
                {pages.content_epoch(page), pages.committed_columns(page), pos});
        }
    }
}

bool valid_demotion(const SessionImpl& session, const Demotion& plan) {
    if (plan.images.size() != plan.image_epochs.size()) return false;
    std::vector<std::uint8_t> allowed_mask(session.checkpoints.size(), 0);
    for (const auto handle : plan.records) {
        if (!session.checkpoints.erasable(handle)) return false;
        allowed_mask[handle.index] = 1;
    }
    const auto& states = session.directory.states();
    if (!plan.images.empty()) {
        std::unordered_set<std::uint32_t> allowed_images, disallowed_images;
        for (std::uint32_t i = 0; i < session.checkpoints.size(); ++i) {
            const auto& slot = session.checkpoints[i];
            if (!slot.value) continue;
            const auto img = slot.value->snapshot.continuation().image.index;
            if (allowed_mask[i])
                allowed_images.insert(img);
            else
                disallowed_images.insert(img);
        }
        for (std::size_t i = 0; i < plan.images.size(); ++i) {
            const auto image = plan.images[i];
            if (!states.valid(image) || !allowed_images.contains(image.index) ||
                disallowed_images.contains(image.index) || !states.device_resident(image) ||
                states.content_epoch(image) != plan.image_epochs[i] ||
                states.role(image) != context::StateRole::CheckpointImmutable ||
                !states.can_release_after_checkpoint_references(
                    image, states.checkpoint_references(image))) {
                return false;
            }
        }
    }
    for (std::uint16_t pool = 0; pool < session.directory.pool_count(); ++pool) {
        if (plan.pages[pool].size() != plan.page_versions[pool].size()) return false;
        if (plan.pages[pool].empty()) continue;
        const auto& store     = session.directory.pool(pool).pages();
        const auto& histories = session.directory.pool(pool).histories();

        struct HistBounds {
            context::HistoryId handle;
            std::uint32_t max_allowed    = 0;
            std::uint32_t max_disallowed = 0;
        };

        std::unordered_map<std::uint32_t, HistBounds> hbounds;
        for (std::uint32_t i = 0; i < session.checkpoints.size(); ++i) {
            const auto& slot = session.checkpoints[i];
            if (!slot.value || pool >= slot.value->snapshot.prefixes().size()) continue;
            const auto& prefix = slot.value->snapshot.prefix(pool);
            const auto h       = prefix.history();
            const auto npages  = context::kv_pages_for_frontier(prefix.frontier());
            auto& entry        = hbounds[h.index];
            entry.handle       = h;
            if (allowed_mask[i])
                entry.max_allowed = std::max(entry.max_allowed, npages);
            else
                entry.max_disallowed = std::max(entry.max_disallowed, npages);
        }
        for (std::size_t i = 0; i < plan.pages[pool].size(); ++i) {
            const auto page    = plan.pages[pool][i];
            const auto version = plan.page_versions[pool][i];
            if (!store.valid(page) || !store.device_resident(page) || !store.can_pin_source(page) ||
                store.source_pins(page) || store.active_history_references(page) ||
                store.content_epoch(page) != version.epoch ||
                store.committed_columns(page) != version.columns) {
                return false;
            }
            if (version.position == UINT32_MAX) {
                // Fallback for plans built without explicit position
                bool found_allowed = false;
                for (const auto& [_, hb] : hbounds) {
                    if (hb.max_disallowed) {
                        for (std::uint32_t p = 0; p < hb.max_disallowed; ++p)
                            if (histories.logical_page(hb.handle, p) == page) return false;
                    }
                    if (!found_allowed && hb.max_allowed) {
                        for (std::uint32_t p = 0; p < hb.max_allowed; ++p)
                            if (histories.logical_page(hb.handle, p) == page) {
                                found_allowed = true;
                                break;
                            }
                    }
                }
                if (!found_allowed) return false;
            } else {
                bool found_allowed = false;
                for (const auto& [_, hb] : hbounds) {
                    if (hb.max_disallowed > version.position &&
                        histories.logical_page(hb.handle, version.position) == page)
                        return false;
                    if (!found_allowed && hb.max_allowed > version.position &&
                        histories.logical_page(hb.handle, version.position) == page)
                        found_allowed = true;
                }
                if (!found_allowed) return false;
            }
        }
    }
    return true;
}

std::shared_ptr<Demotion> demotion_for_group(const SessionImpl& session,
                                             const context::PhysicalReclaim::Group& group,
                                             const ContextDemand& demand, bool needs_state = false,
                                             bool needs_kv               = false,
                                             bool has_device_state_group = false,
                                             const ReclaimProjection* view = nullptr) {
    struct Candidate {
        Image image;
        context::PageId page;
        std::uint32_t position     = UINT32_MAX;
        std::uint32_t record_begin = 0;
        std::uint32_t record_count = 0;
        std::size_t copy_bytes     = 0;
    };

    std::vector<Candidate> candidates;
    std::vector<context::RecordRelease> candidate_records;
    const auto& states = session.directory.states();
    for (const auto image : group.states) {
        if (states.role(image) != context::StateRole::CheckpointImmutable ||
            !states.can_release_after_checkpoint_references(image,
                                                            states.checkpoint_references(image))) {
            continue;
        }
        const auto begin = static_cast<std::uint32_t>(candidate_records.size());
        std::size_t bytes = 0;
        const bool needs_copy = !(view ? view->host_replica(image) : states.host_resident(image));
        for (const auto& record : states.allocations(image)) {
            if (record.domain.memory != context::ContextMemory::Device) continue;
            candidate_records.push_back(record);
            if (needs_copy)
                bytes += session.directory.records()
                             .pool(record.domain)
                             .resolve(record.allocation)
                             .bytes;
        }
        const auto count = static_cast<std::uint32_t>(candidate_records.size()) - begin;
        candidates.push_back({image, {}, UINT32_MAX, begin, count, bytes});
    }
    for (std::uint16_t pool = 0; pool < session.directory.pool_count(); ++pool) {
        const auto& pages = session.directory.pool(pool).pages();
        const auto& parts = pages.layout().parts;
        for (const auto& item : group.pages[pool]) {
            const auto page = item.handle;
            if (!pages.device_resident(page) || pages.source_pins(page) ||
                pages.active_history_references(page) || !pages.can_pin_source(page)) {
                continue;
            }
            const auto begin      = static_cast<std::uint32_t>(candidate_records.size());
            std::size_t bytes     = 0;
            const bool needs_copy = !(view ? view->host_replica(page, item.position) : pages.host_replica_current(page));
            for (const auto& part : parts) {
                if (const auto rec = pages.record(page, context::ContextMemory::Device, part.rank)) {
                    candidate_records.push_back(*rec);
                    if (needs_copy) bytes += part.record.bytes;
                }
            }
            const auto count = static_cast<std::uint32_t>(candidate_records.size()) - begin;
            candidates.push_back({{}, page, item.position, begin, count, bytes});
        }
    }
    if (candidates.empty()) return {};
    std::stable_sort(
        candidates.begin(), candidates.end(), [&](const auto& left, const auto& right) {
            const bool lz = left.copy_bytes == 0;
            const bool rz = right.copy_bytes == 0;
            if (lz != rz) return lz;
            if (needs_state != needs_kv) {
                const bool lp = needs_state ? left.image.valid() : !left.image.valid();
                const bool rp = needs_state ? right.image.valid() : !right.image.valid();
                if (lp != rp) return lp;
            }
            return left.copy_bytes < right.copy_bytes;
        });
    // Prefer synchronous 0-copy Device replica drops before pulling in D2H copies from the
    // same cohort (prevents watermark expansion from turning a 0-copy drop into a GPU transfer).
    std::size_t zero_copy = 0;
    while (zero_copy < candidates.size() && candidates[zero_copy].copy_bytes == 0) ++zero_copy;
    if (zero_copy > 0) {
        candidates.resize(zero_copy);
    } else if (needs_state && !needs_kv && has_device_state_group) {
        // When Device only lacks State blocks and evictable Device State images exist,
        // avoid emitting partial KV-only D2H demotions (or tacking KV pages onto a State
        // demotion) that cannot free a State block without draining an entire KV block.
        std::erase_if(candidates, [](const auto& c) { return !c.image.valid(); });
        if (candidates.empty()) return {};
    }
    ContextReleaseSet released;
    released.records.reserve(candidate_records.size());
    std::vector<std::size_t> ends;
    ends.reserve(candidates.size() + 1);
    ends.push_back(0);
    for (const auto& candidate : candidates) {
        const auto first = candidate_records.begin() + candidate.record_begin;
        released.records.insert(released.records.end(), first, first + candidate.record_count);
        ends.push_back(released.records.size());
    }
    std::size_t count = candidates.size();
    const auto fits = [&](const ContextReleaseSet& r) {
        return (view ? view->assess(demand, r) : session.directory.assess(demand, r)).feasible();
    };
    if (fits(released)) {
        std::size_t low = 1, high = count;
        ContextReleaseSet prefix;
        prefix.records.reserve(released.records.size());
        while (low < high) {
            const auto middle = low + (high - low) / 2;
            prefix.records.assign(released.records.begin(),
                                  released.records.begin() + ends[middle]);
            if (fits(prefix))
                high = middle;
            else
                low = middle + 1;
        }
        count = low;
    }
    auto plan     = std::make_shared<Demotion>();
    plan->owner   = &session;
    plan->records = group.sources;
    std::array<std::vector<std::uint32_t>, 2> positions;
    for (std::size_t i = 0; i < count; ++i) {
        const auto& candidate = candidates[i];
        if (candidate.image.valid())
            plan->images.push_back(candidate.image);
        else {
            plan->pages[candidate.page.pool_id].push_back(candidate.page);
            positions[candidate.page.pool_id].push_back(candidate.position);
        }
    }
    seal(*plan, &positions);
    return plan;
}

} // namespace

std::vector<Image> SessionImpl::checkpoint_images(std::span<const CheckpointHandle> records) const {
    std::vector<Image> images;
    std::unordered_set<std::uint32_t> seen;
    for (const auto handle : records) {
        if (!checkpoints.valid(handle)) continue;
        const auto image = checkpoints.at(handle).snapshot.continuation().image;
        if (seen.insert(image.index).second) images.push_back(image);
    }
    return images;
}

std::vector<context::PageId>
SessionImpl::checkpoint_pages(std::span<const CheckpointHandle> records, std::uint32_t pool) const {
    std::vector<context::PageId> pages;
    std::unordered_set<std::uint32_t> seen;
    for (const auto handle : records) {
        if (!checkpoints.valid(handle)) continue;
        const auto& prefix    = checkpoints.at(handle).snapshot.prefix(pool);
        const auto& histories = directory.pool(pool).histories();
        for (std::uint32_t i = 0; i < context::kv_pages_for_frontier(prefix.frontier()); ++i) {
            const auto page = histories.logical_page(prefix.history(), i);
            if (seen.insert(page.index).second) pages.push_back(page);
        }
    }
    return pages;
}

ContextReleaseSet SessionImpl::footprint(std::span<const CheckpointHandle> input,
                                         bool released) const {
    if (released) {
        const auto pools = reclaim_pools(*this);
        return context::checkpoint_release_set(checkpoints, directory, pools, input)
            .value_or(ContextReleaseSet{});
    }
    ContextReleaseSet result;
    for (const auto image : checkpoint_images(input)) result.append(directory.state_release(image));
    for (std::uint16_t pool = 0; pool < directory.pool_count(); ++pool) {
        for (const auto page : checkpoint_pages(input, pool))
            directory.append_page_release(page, result);
    }
    result.normalize();
    return result;
}

std::size_t SessionImpl::host_released(std::span<const CheckpointHandle> records) const {
    return directory.released_bytes(
        footprint(records, true).replicas(context::ContextMemory::Host));
}

std::shared_ptr<Demotion> SessionImpl::demotion(std::span<const CheckpointHandle> records) const {
    if (!has_host(*this)) return {};
    auto plan   = std::make_shared<Demotion>();
    plan->owner = this;
    for (const auto handle : records) {
        if (checkpoints.valid(handle)) append_unique(plan->records, handle);
    }
    for (const auto image : checkpoint_images(plan->records)) {
        if (directory.states().device_resident(image) && !directory.states().source_pins(image)) {
            plan->images.push_back(image);
        }
    }
    for (std::uint16_t pool = 0; pool < directory.pool_count(); ++pool) {
        const auto& pages = directory.pool(pool).pages();
        for (const auto page : checkpoint_pages(plan->records, pool)) {
            if (pages.device_resident(page) && !pages.source_pins(page) &&
                !pages.active_history_references(page))
                plan->pages[pool].push_back(page);
        }
    }
    seal(*plan);
    return plan->empty() ? nullptr : plan;
}

ContextDemotion SessionImpl::describe_demotion(std::shared_ptr<const Demotion> plan) const {
    ContextDemotion result;
    result.sources = plan->records;
    for (const auto image : plan->images) {
        result.released.merge(
            directory.state_release(image).replicas(context::ContextMemory::Device));
    }
    for (std::uint16_t pool = 0; pool < directory.pool_count(); ++pool) {
        for (const auto page : plan->pages[pool])
            directory.append_page_device_records(page, result.released.records);
    }
    result.released.normalize();
    result.host_bytes = directory.host_write_bytes(host_requirements(*plan));
    result.impl       = std::move(plan);
    return result;
}

ContextDemotion SessionImpl::combine_demotions(std::span<const ContextDemotion> quotes) const {
    auto plan   = std::make_shared<Demotion>();
    plan->owner = this;
    ContextDemotion result;
    std::unordered_set<std::uint32_t> images;
    std::array<std::unordered_set<std::uint32_t>, 2> pages;
    for (const auto& quote : quotes) {
        if (!quote.impl || quote.impl->owner != this)
            throw std::invalid_argument("demotion quote belongs to another session");
        const auto& part = *quote.impl;
        for (const auto source : part.records) append_unique(plan->records, source);
        for (std::size_t i = 0; i < part.images.size(); ++i) {
            if (!images.insert(part.images[i].index).second)
                throw std::invalid_argument("demotion batch contains overlapping State records");
            plan->images.push_back(part.images[i]);
            plan->image_epochs.push_back(part.image_epochs[i]);
        }
        for (std::uint32_t pool = 0; pool < directory.pool_count(); ++pool)
            for (std::size_t i = 0; i < part.pages[pool].size(); ++i) {
                const auto page = part.pages[pool][i];
                if (!pages[pool].insert(page.index).second)
                    throw std::invalid_argument("demotion batch contains overlapping KV records");
                plan->pages[pool].push_back(page);
                plan->page_versions[pool].push_back(part.page_versions[pool][i]);
            }
        result.host_bytes += quote.host_bytes;
        result.released.merge(quote.released);
    }
    result.sources = plan->records;
    result.impl    = std::move(plan);
    return result;
}

context::HostWriteRequirements SessionImpl::host_requirements(const Demotion& plan) const {
    context::HostWriteRequirements write;
    write.kv_pages.resize(directory.pool_count());
    for (const auto image : plan.images)
        write.state_images += !directory.states().host_resident(image);
    for (std::uint16_t pool = 0; pool < directory.pool_count(); ++pool) {
        for (const auto page : plan.pages[pool]) {
            write.kv_pages[pool] += !directory.pool(pool).pages().host_replica_current(page);
        }
    }
    return write;
}

bool SessionImpl::prepare_demotion(context::ContextTransaction& migration, const Demotion& plan,
                                   context::ContextReservation& targets,
                                   const context::HostDemandIds& target_ids) {
    std::vector<Image> redundant;
    auto state_targets =
        target_ids.state.valid() ? targets.take(target_ids.state) : context::RecordReservation{};
    for (const auto image : plan.images) {
        auto& states = directory.states();
        if (!states.valid(image) || !states.device_resident(image) || states.source_pins(image))
            return false;
        if (states.host_resident(image))
            redundant.push_back(image);
        else {
            auto transfer = states.reserve_device_to_host(image, state_targets.split(1));
            if (!transfer) return false;
            migration.add_state_copy(std::move(*transfer), false);
        }
    }
    std::array<std::vector<context::PageId>, 2> redundant_pages;
    for (std::uint16_t pool = 0; pool < directory.pool_count(); ++pool) {
        auto& store = directory.pool(pool).pages();
        std::vector<context::PageId> pages;
        for (const auto page : plan.pages[pool]) {
            if (!store.valid(page) || !store.device_resident(page) || store.source_pins(page) ||
                store.active_history_references(page))
                return false;
            if (store.host_replica_current(page))
                redundant_pages[pool].push_back(page);
            else
                pages.push_back(page);
        }
        if (!pages.empty())
            migration.add_backups(pool, pages, targets.take(target_ids.histories.at(pool)), true);
    }
    for (const auto image : redundant) {
        if (!directory.states().drop_device_replica(image)) {
            throw std::logic_error("State demotion lost exclusivity");
        }
    }
    for (std::uint16_t pool = 0; pool < directory.pool_count(); ++pool) {
        for (const auto page : redundant_pages[pool]) {
            if (!directory.pool(pool).pages().drop_device_replica(page)) {
                throw std::logic_error("KV demotion lost exclusivity");
            }
        }
    }
    return true;
}

context::ReleasePlan<ContextRelease, ContextReleaseSet>
SessionImpl::plan_releases(std::span<const CheckpointHandle> allowed,
                           std::span<const CheckpointHandle> excluded, const ContextDemand&) const {
    auto facts = physical_facts(*this, allowed, excluded);
    context::ReleasePlan<ContextRelease, ContextReleaseSet> result{{}, facts.inventory};
    if (operation) return result;
    for (auto& sources : context::release_groups(facts))
        result.releases.push_back({std::move(sources)});
    return result;
}

ContextReclaimPlan SessionImpl::plan_reclaim(std::span<const CheckpointHandle> allowed,
                                             std::span<const CheckpointHandle> excluded,
                                             const ContextDemand& demand, const ReclaimProjection* view) const {
    auto facts = view ? view->state_->facts(*this, reclaim_pools(*this), allowed, excluded)
                      : physical_facts(*this, allowed, excluded);
    ContextReclaimPlan result;
    result.inventory = facts.inventory;
    if (operation) return result;
    for (auto& sources : context::release_groups(facts))
        result.releases.push_back({std::move(sources)});
    const bool needs_device = demand.empty() || demand.uses_memory(context::ContextMemory::Device);
    if (needs_device && has_host(*this)) {
        bool needs_state            = false;
        bool needs_kv               = false;
        bool has_device_state_group = false;
        if (!demand.empty()) {
            ContextDemand state_only, kv_only;
            for (const auto& item : demand.items) {
                if (const auto* st = std::get_if<context::StateDemand>(&item)) {
                    if (st->memory == context::ContextMemory::Device && st->count > 0)
                        state_only.items.push_back(item);
                } else if (const auto* hd = std::get_if<context::HistoryDemand>(&item)) {
                    for (const auto& rd : hd->records) {
                        if (rd.memory == context::ContextMemory::Device && rd.count > 0) {
                            kv_only.items.push_back(item);
                            break;
                        }
                    }
                }
            }
            const auto needs = [&](const ContextDemand& d) {
                return !d.empty() && !(view ? view->assess(d) : directory.assess(d)).feasible();
            };
            needs_state = needs(state_only);
            needs_kv = needs(kv_only);
            if (needs_state && !needs_kv) {
                const auto& states = directory.states();
                for (const auto& group : facts.groups) {
                    for (const auto image : group.states) {
                        if (states.role(image) == context::StateRole::CheckpointImmutable &&
                            states.can_release_after_checkpoint_references(
                                image, states.checkpoint_references(image))) {
                            has_device_state_group = true;
                            break;
                        }
                    }
                    if (has_device_state_group) break;
                }
            }
        }
        for (const auto& group : facts.groups) {
            if (auto plan = demotion_for_group(*this, group, demand, needs_state, needs_kv,
                                               has_device_state_group, view)) {
                auto quote = describe_demotion(std::move(plan));
                if (view) quote.host_bytes = directory.host_write_bytes(view->demotion_host_requirements(quote));
                result.demotions.push_back(std::move(quote));
            }
        }
    }
    return result;
}

runtime::ContextStart SessionImpl::start_demote(const ContextDemotion& quote,
                                                std::span<const CheckpointHandle> victims) {
    if (operation || !quote.impl || quote.impl->owner != this || !has_host(*this) ||
        quote.sources != quote.impl->records || !valid_demotion(*this, *quote.impl)) {
        return runtime::ContextStart::Stale;
    }
    const auto current = describe_demotion(quote.impl);
    if (current.host_bytes != quote.host_bytes || current.released != quote.released) {
        return runtime::ContextStart::Stale;
    }
    for (const auto victim : victims) {
        if (!checkpoints.erasable(victim) ||
            std::find(quote.sources.begin(), quote.sources.end(), victim) != quote.sources.end()) {
            return runtime::ContextStart::Stale;
        }
    }
    if (quote.host_bytes == 0 && victims.empty()) {
        // Every target already has a current Host replica; drop redundant Device replicas
        // synchronously.
        context::ContextTransaction migration(directory);
        context::ContextReservation empty_targets;
        if (!prepare_demotion(migration, *quote.impl, empty_targets, {}))
            return runtime::ContextStart::Stale;
        return runtime::ContextStart::Started;
    }
    ContextDemand demand;
    const auto target_ids = demand.add_host(host_requirements(*quote.impl));
    const auto placement  = directory.assess(demand, footprint(victims, true));
    if (!placement.feasible()) return runtime::ContextStart::Stale;
    if (placement.requires_maintenance() && executor->has_pending_work()) {
        return runtime::ContextStart::Deferred;
    }
    auto execution = executor->try_reserve(runtime::FrameKind::Context);
    if (!execution) return runtime::ContextStart::Deferred;
    DemoteOperation action{quote.impl, {}, target_ids};
    action.sources.reserve(quote.sources.size());
    for (const auto source : quote.sources) action.sources.push_back(checkpoints.lease(source));
    for (const auto victim : victims) {
        if (!checkpoints.erase(victim))
            throw std::logic_error("Prepared Host victim changed before demotion");
    }
    auto reserved = directory.reserve(demand);
    if (!reserved.reservation)
        throw std::logic_error("Prepared Host placement changed before demotion");
    try {
        if (!reserved.reservation->ready()) {
            auto maintenance = directory.prepare_maintenance(std::move(*reserved.reservation),
                                                             reserved.assessment);
            operation        = std::make_unique<ContextOperation>(
                std::move(maintenance), std::move(action), std::move(*execution));
            operation->preparing_resources = true;
        } else {
            operation = std::make_unique<ContextOperation>(directory, std::move(action),
                                                           std::move(*execution));
            if (!prepare_demotion(operation->migration, *quote.impl, *reserved.reservation,
                                  target_ids)) {
                throw std::logic_error("Prepared demotion lost its destination");
            }
        }
        submit_context();
        return runtime::ContextStart::Started;
    } catch (...) {
        cancel_operation();
        throw;
    }
}

runtime::ContextStart SessionImpl::try_pending_maintenance() {
    if (!pending_maintenance) return runtime::ContextStart::Stale;
    if (operation || compute || executor->has_pending_work())
        return runtime::ContextStart::Deferred;
    auto execution = executor->try_reserve(runtime::FrameKind::Context);
    if (!execution) return runtime::ContextStart::Deferred;
    auto migration = directory.prepare_maintenance(*pending_maintenance);
    if (!migration) {
        pending_maintenance.reset();
        return runtime::ContextStart::Stale;
    }
    operation = std::make_unique<ContextOperation>(std::move(*migration), MaintenanceOperation{},
                                                   std::move(*execution));
    pending_maintenance.reset();
    try {
        submit_context();
    } catch (...) {
        cancel_operation();
        throw;
    }
    return runtime::ContextStart::Started;
}

} // namespace ninfer::models::qwen4::detail

namespace ninfer::models::qwen4 {

ReclaimProjection Session::project_reclaim() const { return ReclaimProjection(*this); }

ReclaimProjection::ReclaimProjection(const Session& s)
    : session_(s), state_(std::make_unique<State>(s.impl_->directory.records())) {}
ReclaimProjection::~ReclaimProjection() = default;

bool ReclaimProjection::valid_checkpoint(CheckpointHandle h) const {
    return session_.valid_checkpoint(h) && std::ranges::find(state_->retired, h) == state_->retired.end();
}

ContextAssessment ReclaimProjection::assess(const ContextDemand& demand, const ContextReleaseSet& delta) const {
    auto released = state_->logical;
    released.merge(delta);
    return session_.impl_->directory.assess(demand, released, &state_->records);
}

std::optional<ContextDemand> ReclaimProjection::watermark_demand(const ContextAssessment& a, std::uint32_t lanes) const {
    return session_.impl_->directory.watermark_demand(a, lanes, state_->logical, &state_->records);
}

ContextReclaimPlan ReclaimProjection::plan_reclaim(std::span<const CheckpointHandle> allowed,
    std::span<const CheckpointHandle> excluded, const ContextDemand& demand) const {
    return session_.impl_->plan_reclaim(allowed, excluded, demand, this);
}

context::ReleasePlan<ContextRelease, ContextReleaseSet>
ReclaimProjection::plan_releases(std::span<const CheckpointHandle> allowed,
    std::span<const CheckpointHandle> excluded, const ContextDemand&) const {
    auto& s = *session_.impl_;
    auto facts = state_->facts(s, detail::reclaim_pools(s), allowed, excluded);
    context::ReleasePlan<ContextRelease, ContextReleaseSet> result{{}, facts.inventory};
    for (auto& group : context::release_groups(facts)) result.releases.push_back({std::move(group)});
    return result;
}

std::uint64_t ReclaimProjection::released_bytes(const ContextReleaseSet& release, const ContextAssessment& a) const {
    std::uint64_t bytes = 0;
    for (const auto& r : release.records)
        if (std::ranges::any_of(a.placement.domains, [&](const auto& d) { return d.domain == r.domain; }))
            bytes += state_->records.pool(r.domain).resolve(r.allocation).bytes;
    return bytes;
}

std::uint64_t ReclaimProjection::useful_release_bytes(const ContextReleaseSet& r, const ContextAssessment& a) const {
    return session_.impl_->directory.useful_release_bytes(r, a, &state_->records);
}
runtime::ContextReleaseMeasure ReclaimProjection::release_measure(const ContextReleaseSet& r, const ContextAssessment& a) const {
    return session_.impl_->directory.release_measure(r, a, &state_->records);
}
bool ReclaimProjection::can_place_host(const Session::HostRequirement& w, const ContextReleaseSet& r) const {
    return assess(session_.host_demand(w), r).feasible();
}
bool ReclaimProjection::host_replica(context::StateId image) const {
    return session_.impl_->directory.states().host_resident(image) &&
           std::ranges::find(state_->dropped_host.states, image) == state_->dropped_host.states.end();
}
bool ReclaimProjection::host_replica(context::PageId page, std::uint32_t position) const {
    const auto& pool = session_.impl_->directory.pool(page.pool_id);
    const auto& pages = pool.pages();
    if (std::ranges::find(state_->dropped_host.pages, page) != state_->dropped_host.pages.end()) return false;
    if (pages.host_replica_current(page)) return true;
    const auto& retired = state_->retired_prefixes[page.pool_id];
    if (retired.empty() || !pages.host_covers(page, 0)) return false;
    auto columns = UINT32_MAX;
    for (const auto& part : pages.layout().parts)
        columns = std::min(columns, pages.host_coverage(page, part.rank));
    return pool.histories().required_above_after(page, position, columns, retired) == 0;
}
Session::HostRequirement ReclaimProjection::demotion_host_requirements(const ContextDemotion& plan) const {
    Session::HostRequirement host;
    host.kv_pages.resize(session_.impl_->directory.pool_count());
    for (auto image : plan.impl->images) host.state_images += !host_replica(image);
    for (std::size_t i = 0; i < host.kv_pages.size(); ++i)
        for (std::size_t j = 0; j < plan.impl->pages[i].size(); ++j)
            host.kv_pages[i] += !host_replica(plan.impl->pages[i][j], plan.impl->page_versions[i][j].position);
    return host;
}
std::vector<Session::RecoveryPoint> ReclaimProjection::recovery_points(
    const ContextReleaseSet& additional, std::span<const CheckpointHandle> selected) const {
    auto removed = state_->moved;
    removed.merge(additional);
    return session_.recovery_points_in(removed, selected, this);
}
std::vector<runtime::ContextTransferRequirement> ReclaimProjection::demotion_work(
    const ContextDemotion& plan, const ContextReleaseSet& victims) const {
    const auto host = demotion_host_requirements(plan);
    auto work = context::demotion_work(session_.impl_->directory, plan.released, false,
                                       context::RecordReleaseLookup(state_->dropped_host.records));
    auto moves = context::maintenance_work(assess(session_.host_demand(host), victims));
    work.insert(work.end(), moves.begin(), moves.end());
    return work;
}

void ReclaimProjection::project_demotion(const ContextDemotion& plan,
    std::span<const CheckpointHandle> victims, const ContextReleaseSet& released) {
    auto& v = *state_;
    const auto& directory = session_.impl_->directory;
    const auto host = demotion_host_requirements(plan);
    v.retired.insert(v.retired.end(), victims.begin(), victims.end());
    for (auto h : victims)
        for (const auto& prefix : session_.impl_->checkpoints.at(h).snapshot.prefixes())
            v.retired_prefixes[prefix.history().pool_id].push_back(&prefix);
    auto logical = released;
    for (auto r : logical.records) v.records.write(r.domain).release(r.allocation);
    logical.records.clear();
    v.logical.merge(logical);

    // Reserve the complete destination batch before dropping *any* Device source.
    // Use the real allocator and its record classes; the clones own no payload.
    for (const auto& rank : directory.records().ranks()) {
        const context::ContextDomainId domain{rank.rank, context::ContextMemory::Host};
        std::vector<RecordRequest> requests;
        const auto& device = directory.records().pool({rank.rank, context::ContextMemory::Device});
        const auto cls = [&](AllocationId id) { return device.resolve(id).record_class; };
        const auto& states = directory.states();
        if (host.state_images)
            requests.push_back({cls(states.device_binding(plan.impl->images.front(), rank.rank).allocation),
                                host.state_images});
        for (std::size_t i = 0; i < host.kv_pages.size(); ++i)
            if (host.kv_pages[i])
                requests.push_back({cls(directory.pool(i).pages().physical(plan.impl->pages[i].front(), rank.rank).allocation),
                                    host.kv_pages[i]});
        if (requests.empty()) continue;
        auto& pool = v.records.write(domain);
        auto reserved = pool.reserve(requests);
        if (!reserved.reservation) throw std::logic_error("projected demotion lost its Host destination");
        if (pool.has_maintenance()) {
            pool.begin_maintenance();
            pool.complete_maintenance();
        }
        const auto copy = [&](AllocationId source) {
            v.destinations.emplace(std::pair{source.pool_id, source.index},
                context::RecordRelease{domain, reserved.reservation->materialize(cls(source))});
        };
        for (auto image : plan.impl->images)
            if (!host_replica(image)) copy(states.device_binding(image, rank.rank).allocation);
        for (std::size_t i = 0; i < host.kv_pages.size(); ++i) {
            const auto& pages = directory.pool(i).pages();
            for (std::size_t j = 0; j < plan.impl->pages[i].size(); ++j) {
                const auto page = plan.impl->pages[i][j];
                if (host_replica(page, plan.impl->page_versions[i][j].position)) continue;
                copy(pages.physical(page, rank.rank).allocation);
                if (const auto stale = pages.record(page, context::ContextMemory::Host, rank.rank);
                    stale && pool.valid(stale->allocation))
                    pool.release(stale->allocation);
            }
        }
    }
    for (auto r : plan.released.records) v.records.write(r.domain).release(r.allocation);
    v.moved.merge(plan.released);
    v.moved.states.insert(v.moved.states.end(), plan.impl->images.begin(), plan.impl->images.end());
    for (const auto& pages : plan.impl->pages)
        v.moved.pages.insert(v.moved.pages.end(), pages.begin(), pages.end());
}

ContextAssessment Session::assess(const ContextDemand& demand,
                                  const ContextReleaseSet& released) const {
    return impl_->directory.assess(demand, released);
}

bool Session::releases_metadata(const ContextReleaseSet& released,
                                const ContextAssessment& assessment) const {
    return assessment.metadata_contribution(released);
}

std::uint64_t Session::released_bytes(const ContextReleaseSet& released,
                                      const ContextAssessment& assessment) const {
    ContextReleaseSet relevant;
    for (const auto& record : released.records) {
        if (std::any_of(assessment.placement.domains.begin(), assessment.placement.domains.end(),
                        [&](const auto& domain) { return domain.domain == record.domain; })) {
            relevant.records.push_back(record);
        }
    }
    return impl_->directory.released_bytes(relevant);
}

std::uint64_t Session::useful_release_bytes(const ContextReleaseSet& released,
                                            const ContextAssessment& assessment) const {
    return impl_->directory.useful_release_bytes(released, assessment);
}

std::vector<std::uint64_t> Session::release_limits(const ContextAssessment& assessment) const {
    return impl_->directory.release_limits(assessment);
}

runtime::ContextReleaseMeasure Session::release_measure(const ContextReleaseSet& released,
                                                        const ContextAssessment& assessment) const {
    return impl_->directory.release_measure(released, assessment);
}

runtime::ContextStart Session::start_maintenance(const ContextAssessment& assessment) {
    auto& session = *impl_;
    if (session.operation || session.pending_maintenance || session.compute ||
        session.executor->has_pending_work())
        return runtime::ContextStart::Deferred;
    const auto current = session.directory.assess(assessment.demand);
    if (!current.requires_maintenance()) return runtime::ContextStart::Stale;
    session.pending_maintenance = current;
    const auto started          = session.try_pending_maintenance();
    // A Deferred public submission belongs to the caller's retry decision. It must not
    // later execute from poll() after that decision has been abandoned or repriced.
    if (started == runtime::ContextStart::Deferred) session.pending_maintenance.reset();
    return started;
}

std::size_t Session::host_bytes_released(std::span<const CheckpointHandle> records) const {
    return impl_->host_released(records);
}

context::RecoveryEvaluation<>
Session::evaluate_recovery(std::span<const CheckpointHandle> advertised) const {
    impl_->recovery_index.synchronize(
        context::RecoveryStoreView{impl_->checkpoints, impl_->prefixes});
    return impl_->recovery_index.evaluate(advertised);
}

CheckpointSummary Session::checkpoint_summary(CheckpointHandle handle) const {
    CheckpointSummary result;
    static_cast<CheckpointMetadata&>(result) = checkpoint_metadata(handle);
    result.key                               = checkpoint_key(handle);
    return result;
}

context::ReleasePlan<ContextRelease, ContextReleaseSet>
Session::plan_releases(std::span<const CheckpointHandle> allowed,
                       std::span<const CheckpointHandle> excluded,
                       const ContextDemand& demand) const {
    return impl_->plan_releases(allowed, excluded, demand);
}

ContextReclaimPlan Session::plan_reclaim(std::span<const CheckpointHandle> allowed,
                                         std::span<const CheckpointHandle> excluded,
                                         const ContextDemand& demand) const {
    return impl_->plan_reclaim(allowed, excluded, demand);
}

runtime::ContextStart Session::start_demote(const ContextDemotion& quote,
                                            std::span<const CheckpointHandle> victims) {
    return impl_->start_demote(quote, victims);
}

Session::HostRequirement Session::demotion_host_requirements(const ContextDemotion& quote) const {
    if (!quote.impl || quote.impl->owner != impl_.get()) {
        throw std::invalid_argument("Demotion quote belongs to another Session");
    }
    return impl_->host_requirements(*quote.impl);
}

std::size_t Session::host_write_bytes(const HostRequirement& write) const {
    return impl_->directory.host_write_bytes(write);
}

ContextDemotion Session::combine_demotions(std::span<const ContextDemotion> quotes) const {
    return impl_->combine_demotions(quotes);
}

ContextDemand Session::host_demand(const HostRequirement& write) const {
    return impl_->directory.host_demand(write);
}

bool Session::can_place_host(const HostRequirement& write,
                             const ContextReleaseSet& released) const {
    return impl_->directory.plan_host(write, released).feasible();
}

namespace {
template<class DropState, class DropPage>
std::size_t release_redundant(detail::SessionImpl& session, std::span<const CheckpointHandle> excluded,
                              std::optional<SequenceHandle> keep, DropState drop_state, DropPage drop_page) {
    if (!detail::has_host(session)) return 0;
    std::unordered_set<std::uint32_t> protected_images;
    for (const auto image : session.checkpoint_images(excluded))
        protected_images.insert(image.index);
    std::vector<CheckpointHandle> all;
    for (std::uint32_t i = 0; i < session.checkpoints.size(); ++i) {
        const auto handle = session.checkpoints.handle(i);
        if (session.checkpoints.valid(handle)) all.push_back(handle);
    }
    std::size_t released_bytes = 0;
    for (const auto image : session.checkpoint_images(all)) {
        if (protected_images.contains(image.index) ||
            (keep && session.valid(*keep) && session.sequence(*keep).continuation.image == image))
            continue;
        const auto records =
            session.directory.state_release(image).replicas(context::ContextMemory::Host);
        const auto bytes = session.directory.released_bytes(records);
        if (drop_state(image, records)) released_bytes += bytes;
    }
    for (std::uint16_t pool = 0; pool < session.directory.pool_count(); ++pool) {
        std::unordered_set<std::uint32_t> protected_pages;
        for (const auto page : session.checkpoint_pages(excluded, pool))
            protected_pages.insert(page.index);
        auto& pages = session.directory.pool(pool).pages();
        for (const auto page : session.checkpoint_pages(all, pool)) {
            if (protected_pages.contains(page.index)) continue;
            const auto records = pages.records(page, context::ContextMemory::Host);
            for (const auto& record : records) {
                const auto size = session.directory.records()
                                      .pool(record.domain)
                                      .resolve(record.allocation)
                                      .bytes;
                if (drop_page(page, record)) released_bytes += size;
            }
        }
    }
    return released_bytes;
}
} // namespace

std::size_t Session::release_redundant_host(std::span<const CheckpointHandle> excluded,
                                          std::optional<SequenceHandle> keep) {
    auto& d = impl_->directory;
    return release_redundant(*impl_, excluded, keep,
        [&](auto image, const auto&) { return d.states().drop_host_replica(image); },
        [&](auto page, auto r) { return d.pool(page.pool_id).pages().drop_host_replica(page, r.domain.rank); });
}

std::size_t ReclaimProjection::release_redundant_host(std::span<const CheckpointHandle> excluded) {
    auto& state = *state_;
    const auto& d = session_.impl_->directory;
    return release_redundant(*session_.impl_, excluded, {}, [&](auto image, const auto& records) {
        if (!d.states().can_drop_host_replica(image) || !host_replica(image) ||
            std::ranges::find(state.moved.states, image) != state.moved.states.end() ||
            std::ranges::find(state.logical.states, image) != state.logical.states.end()) return false;
        for (auto r : records.records) {
            state.records.write(r.domain).release(r.allocation);
            state.dropped_host.records.push_back(r);
        }
        state.dropped_host.states.push_back(image);
        return true;
    }, [&](auto page, auto r) {
        if (!d.pool(page.pool_id).pages().can_drop_host_replica(page, r.domain.rank) ||
            !state.records.pool(r.domain).valid(r.allocation) ||
            std::ranges::find(state.moved.pages, page) != state.moved.pages.end()) return false;
        state.records.write(r.domain).release(r.allocation);
        state.dropped_host.pages.push_back(page);
        state.dropped_host.records.push_back(r);
        return true;
    });
}

} // namespace ninfer::models::qwen4

namespace ninfer::models::qwen4 {

context::MetadataBudget& Session::recovery_budget() const {
    return impl_->recovery_metadata.budget();
}

std::vector<Session::RecoveryPoint>
Session::recovery_points(const ContextReleaseSet& removed_device,
                         std::span<const CheckpointHandle> selected) const {
    return recovery_points_in(removed_device, selected, nullptr);
}

std::vector<Session::RecoveryPoint>
Session::recovery_points_in(const ContextReleaseSet& removed_device,
                            std::span<const CheckpointHandle> selected, const ReclaimProjection* view) const {
    const auto& p = *impl_;
    const context::RecordReleaseLookup removed(removed_device.records);
    std::vector<CheckpointHandle> handles;
    std::vector<const detail::Snapshot*> snapshots;
    std::vector<const detail::Snapshot*> retired;
    if (view)
        for (auto h : view->state_->retired) retired.push_back(&p.checkpoints.at(h).snapshot);
    const auto live = [&](CheckpointHandle h) { return view ? view->valid_checkpoint(h) : p.checkpoints.valid(h); };
    if (selected.empty()) {
        for (std::uint32_t i = 0; i < p.checkpoints.size(); ++i) {
            const auto handle = p.checkpoints.handle(i);
            if (!live(handle)) continue;
            handles.push_back(handle);
            snapshots.push_back(&p.checkpoints.at(handle).snapshot);
        }
    } else {
        handles.reserve(selected.size());
        for (const auto handle : selected) {
            if (!live(handle)) continue;
            if (selected.size() > 1 &&
                std::find(handles.begin(), handles.end(), handle) != handles.end())
                continue;
            handles.push_back(handle);
        }
        if (handles.size() > 1)
            std::sort(handles.begin(), handles.end(),
                      [](auto a, auto b) { return a.index < b.index; });
        snapshots.reserve(handles.size());
        for (const auto handle : handles) snapshots.push_back(&p.checkpoints.at(handle).snapshot);
    }
    auto restores = context::batch_restore_requirements(p.directory, snapshots, removed);
    std::vector<RecoveryPoint> result;
    result.reserve(handles.size());
    for (std::size_t idx = 0; idx < handles.size(); ++idx) {
        const auto handle  = handles[idx];
        const auto& record = p.checkpoints.at(handle);
        runtime::RecoveryDescription value;
        value.restores.reserve(1);
        value.placement = {};
        value.prefix    = record.snapshot.input_prefix().id();
        value.frontier  = record.frontier();
        value.work      = record.recovery_work_cache.lock();
        if (!value.work) {
            value.work = context::recovery_work(recovery_budget(), p.prefixes, value.prefix,
                                                p.shape.prefill_chunk, p.plan.vision_max_features);
            record.recovery_work_cache = value.work;
        }
        const auto image   = record.snapshot.continuation().image;
        const auto& states = p.directory.states();
        if (const auto transfer = p.plan.draft_fork_transfer();
            transfer && states.device_resident(image) &&
            (!(view ? view->host_replica(image) : states.host_resident(image)) || states.source_pins(image)) &&
            std::ranges::none_of(restores[idx], [](const auto& restore) {
                return restore.image_count &&
                       restore.direction == runtime::ContextTransferDirection::HostToDevice;
            }))
            restores[idx].push_back(*transfer);
        value.restores.push_back({value.placement, std::move(restores[idx]),
                                  record.snapshot.replay_requirements(p.directory, retired)});
        result.push_back(
            {handle, context::recovery_description(recovery_budget(), std::move(value))});
    }
    return result;
}

std::shared_ptr<const runtime::RecoveryDescription>
Session::recovery_target(const RequestBasePlan& base, std::uint32_t f, runtime::PlacementId target,
                         runtime::CaptureStorage storage) const {
    if (target.value || !base.plan_ || !f || f > base.summary().prompt_tokens)
        throw std::invalid_argument("invalid Qwen4 recovery target");
    runtime::RecoveryDescription value;
    value.placement = target;
    value.frontier  = f;
    value.prefix    = base.plan_->query.endpoint(f);
    value.work =
        context::recovery_work(recovery_budget(), f, base.plan_->media, impl_->shape.prefill_chunk,
                               impl_->plan.vision_max_features);
    value.restores.push_back({target, {}});
    if (storage == runtime::CaptureStorage::Host)
        for (const auto& part : impl_->plan.context.state.layouts.front().parts) {
            runtime::ContextTransferRequirement transfer;
            transfer.direction   = runtime::ContextTransferDirection::HostToDevice;
            transfer.rank        = part.rank;
            transfer.image_count = 1;
            transfer.work        = {part.image_bytes, 1};
            value.restores.back().transfers.push_back(transfer);
        }
    return context::recovery_description(recovery_budget(), std::move(value));
}

std::vector<runtime::ContextTransferRequirement>
Session::demotion_work(const ContextDemotion& plan, const ContextReleaseSet& host_released) const {
    if (!plan.impl || plan.impl->owner != impl_.get())
        throw std::invalid_argument("demotion quote belongs to another session");
    auto work  = context::demotion_work(impl_->directory, plan.released);
    auto moves = context::maintenance_work(
        impl_->directory.assess(host_demand(demotion_host_requirements(plan)), host_released));
    work.insert(work.end(), moves.begin(), moves.end());
    return work;
}

runtime::PauseCostQuote Session::pause_cost(SequenceHandle h, const PauseOption& option,
                                            std::span<const CheckpointHandle> sources,
                                            std::span<const CheckpointHandle> victims) const {
    const auto& p = *impl_;
    const auto& s = p.sequence(h);
    const auto end =
        s.phase == detail::Phase::Replay ? s.replay_target : s.continuation.metadata.main_frontier;
    const auto work = [&](std::uint32_t begin) {
        return models::vision::recovery_work(
            s.request->prompt.vision_items, [](const auto& item) -> const auto& { return item; },
            begin, end, p.shape.prefill_chunk, p.plan.vision_max_features);
    };
    runtime::PauseCostQuote quote;
    quote.work =
        context::maintenance_work(p.directory.assess(option.demand, p.footprint(victims, true)));
    if (option.action.kind == runtime::PauseKind::ReleaseAndReplay) {
        context::PrefixQuery query(p.prefixes, s.request->domain,
                                   s.request->identity_view(s.ledger.view()));
        quote.recovery.push_back({work(0), {}});
        for (auto source : sources) {
            if (!p.checkpoints.valid(source)) continue;
            const auto& c = p.checkpoints.at(source);
            if (c.frontier() > end ||
                p.prefixes.domain(c.snapshot.input_prefix().id()) != s.request->domain ||
                !query.matches(c.snapshot.input_prefix().id()))
                continue;
            auto transfers = c.snapshot.restore_requirements(p.directory);
            if (c.frontier() < end) {
                const auto tail = c.snapshot.replay_requirements(p.directory);
                transfers.insert(transfers.end(), tail.begin(), tail.end());
            }
            quote.recovery.push_back({work(c.frontier()), std::move(transfers)});
        }
    } else {
        runtime::RecoveryRouteWork route{work(s.continuation.metadata.main_frontier), {}};
        if (option.host_write) {
            auto copies = context::host_write_work(p.directory, *option.host_write);
            quote.work.insert(quote.work.end(), copies.begin(), copies.end());
            std::vector<context::HistoryId> histories;
            for (std::uint32_t pool = 0; pool < p.pool_count(); ++pool)
                histories.push_back(s.histories[pool].handle());
            route.transfers = context::pause_restore_work(p.directory, s.continuation.image,
                                                          histories, option.released);
        }
        quote.recovery.push_back(std::move(route));
    }
    return quote;
}

runtime::CaptureCostQuote Session::capture_cost(SequenceHandle h, std::uint32_t frontier,
                                                runtime::CaptureStorage storage) const {
    const auto& s = impl_->sequence(h);
    const bool host =
        storage == runtime::CaptureStorage::Host ||
        (storage == runtime::CaptureStorage::Automatic && s.capture && s.capture->host.has_value());
    runtime::CaptureCostQuote quote;
    quote.retained =
        recovery_target(RequestBasePlan(s.request), frontier, {},
                        host ? runtime::CaptureStorage::Host : runtime::CaptureStorage::Device);
    quote.work = quote.retained->restores.front().transfers;
    for (auto& transfer : quote.work)
        transfer.direction = runtime::ContextTransferDirection::DeviceToHost;
    if (!host)
        if (const auto transfer = impl_->plan.draft_fork_transfer())
            quote.work.push_back(*transfer);
    return quote;
}

std::vector<runtime::ContextTransferRequirement>
Session::maintenance_work(const ContextAssessment& assessment) const {
    return context::maintenance_work(assessment);
}

} // namespace ninfer::models::qwen4
