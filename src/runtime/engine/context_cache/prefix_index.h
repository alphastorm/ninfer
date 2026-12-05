#pragma once

#include "runtime/contract/recovery.h"

#include <algorithm>
#include <exception>
#include <list>
#include <unordered_map>
#include <vector>

namespace ninfer::runtime {

// Runtime indexes cache visibility. Native owns exact semantic prefix matching and lifetime.
template <class Model>
class PrefixIndex {
public:
    using Handle  = typename Model::CheckpointHandle;
    using Session = typename Model::Session;
    using Base    = typename Model::RequestBasePlan;

    PrefixIndex()                                  = default;
    PrefixIndex(const PrefixIndex&)                = delete;
    PrefixIndex& operator=(const PrefixIndex&)     = delete;
    PrefixIndex(PrefixIndex&&) noexcept            = default;
    PrefixIndex& operator=(PrefixIndex&&) noexcept = default;

    void insert(Session& session, Handle handle, CheckpointRole role) {
        insert(session.checkpoint_prefix(handle), handle, role);
    }

    void insert(PrefixId prefix, Handle handle, CheckpointRole role) {
        if (entries_.contains(handle)) return;
        auto& group = prefixes_[prefix];
        try {
            group.push_back({handle, role});
            try {
                entries_.emplace(handle, Location{prefix, std::prev(group.end())});
            } catch (...) {
                group.pop_back();
                throw;
            }
        } catch (...) {
            if (group.empty()) prefixes_.erase(prefix);
            throw;
        }
        ++counters(role).retained;
        ++counters(role).published;
    }

    void reserve_adoption(const PrefixIndex& staged) {
        entries_.reserve(entries_.size() + staged.entries_.size());
        prefixes_.reserve(prefixes_.size() + staged.prefixes_.size());
    }
    bool fits_adoption(const PrefixIndex& staged) const noexcept {
        // Both tables retain the default maximum load factor (one).
        return entries_.size() + staged.entries_.size() <= entries_.bucket_count() &&
               prefixes_.size() + staged.prefixes_.size() <= prefixes_.bucket_count();
    }
    void adopt(PrefixIndex& staged) noexcept {
        // New handles are uniquely reserved by Native. Coincident semantic prefixes share
        // the destination group; splice preserves the iterators in staged.entries_.
        while (!staged.prefixes_.empty()) {
            auto node = staged.prefixes_.extract(staged.prefixes_.begin());
            auto where = prefixes_.insert(std::move(node));
            if (!where.inserted)
                where.position->second.splice(where.position->second.end(), where.node.mapped());
        }
        while (!staged.entries_.empty()) {
            auto node = staged.entries_.extract(staged.entries_.begin());
            auto& count = counters(node.mapped().entry->role);
            ++count.retained;
            ++count.published;
            entries_.insert(std::move(node));
        }
    }

    void erase(Handle handle, bool reclaimed = false) {
        const auto found = entries_.find(handle);
        if (found == entries_.end()) return;
        auto& value = counters(found->second.entry->role);
        --value.retained;
        ++value.released;
        if (reclaimed) ++value.reclaimed;
        const auto group = prefixes_.find(found->second.prefix);
        group->second.erase(found->second.entry);
        if (group->second.empty()) prefixes_.erase(group);
        entries_.erase(found);
    }

    [[nodiscard]] const PrefixCacheStatistics& statistics() const noexcept { return statistics_; }

    void record_adoption(CheckpointRole role, std::uint64_t tokens) noexcept {
        auto& value = counters(role);
        ++value.adopted;
        value.reused_tokens += tokens;
    }

    // The catalog owns scope and may move references without changing native prefix identity.
    template <class Visible>
    [[nodiscard]] std::vector<Handle> matches(const Session& session, const Base& base,
                                               Visible&& visible) const {
        std::vector<Handle> result;
        for (const auto prefix : session.matching_prefixes(base)) {
            const auto found = prefixes_.find(prefix);
            if (found == prefixes_.end()) continue;
            for (auto entry = found->second.rbegin(); entry != found->second.rend(); ++entry)
                if (visible(entry->handle)) result.push_back(entry->handle);
        }
        return result;
    }

    void clear() noexcept {
        for (auto* value : {&statistics_.input_replay, &statistics_.long_anchor,
                            &statistics_.shared_prefix, &statistics_.continuation}) {
            value->released += value->retained;
            value->retained = 0;
        }
        entries_.clear();
        prefixes_.clear();
    }
private:
    struct Entry {
        Handle handle;
        CheckpointRole role;
    };

    struct Location {
        PrefixId prefix;
        typename std::list<Entry>::iterator entry;
    };

    struct HandleHash {
        std::size_t operator()(Handle h) const noexcept { return h.index; }
    };

    struct PrefixHash {
        std::size_t operator()(PrefixId h) const noexcept {
            return h.index ^ (h.generation * 0x9e3779b97f4a7c15ULL);
        }
    };

    PrefixCacheCounters& counters(CheckpointRole role) noexcept {
        switch (role) {
        case CheckpointRole::InputReplay:
            return statistics_.input_replay;
        case CheckpointRole::LongAnchor:
            return statistics_.long_anchor;
        case CheckpointRole::SharedPrefix:
            return statistics_.shared_prefix;
        case CheckpointRole::Continuation:
            return statistics_.continuation;
        }
        std::terminate();
    }

    std::unordered_map<Handle, Location, HandleHash> entries_;
    std::unordered_map<PrefixId, std::list<Entry>, PrefixHash> prefixes_;
    PrefixCacheStatistics statistics_;
};
} // namespace ninfer::runtime
