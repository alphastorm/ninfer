#pragma once

#include "ninfer/observability/snapshot.h"

namespace ninfer::serve {

inline const char* prefix_reuse_path_name(ninfer::PrefixReusePath path) noexcept {
    switch (path) {
    case ninfer::PrefixReusePath::Root:
        return "root";
    case ninfer::PrefixReusePath::Checkpoint:
        return "checkpoint";
    case ninfer::PrefixReusePath::PrivateEndpoint:
        return "private_endpoint";
    case ninfer::PrefixReusePath::PrivateInputReplay:
        return "private_input_replay";
    case ninfer::PrefixReusePath::PrivateLongAnchor:
        return "private_long_anchor";
    case ninfer::PrefixReusePath::SharedStablePrefix:
        return "shared_stable_prefix";
    }
    return "unknown";
}

struct CacheResourceOccupancy {
    std::uint64_t device_states = 0, host_states = 0, host_history_bytes = 0;
};

inline CacheResourceOccupancy cache_resource_occupancy(const RuntimeStats& runtime) noexcept {
    CacheResourceOccupancy result;
    for (const auto& resource : runtime.context_resources) {
        if (!resource.history_pool) {
            (resource.domain == ContextMemoryDomain::Host ? result.host_states : result.device_states) += resource.live_records;
        } else if (resource.domain == ContextMemoryDomain::Host) {
            result.host_history_bytes += resource.live_bytes;
        }
    }
    return result;
}

} // namespace ninfer::serve
