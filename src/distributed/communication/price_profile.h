#pragma once

#include "core/price_profile.h"
#include "core/price_refusal.h"
#include "distributed/communication.h"

#include <algorithm>

namespace ninfer::distributed {
inline void append_price_route(price_profile::Fingerprint& key, const ResolvedGroupRoute& route) {
    // The public NCCL communicator API exposes neither the selected net plugin
    // nor its device. In particular, initialization can fall back from IB to sockets.
    if (route.routing.peers == CommunicationBackend::Nccl ||
        std::ranges::any_of(route.routing.collectives, [](const CollectiveRoute& r) {
            return r.backend == CommunicationBackend::Nccl;
        }))
        throw price_profile::Refusal(SpeculativeCostTableRefusal::UnattestedTransport,
                                     "NCCL does not expose the selected transport/device");
    key.append(route);
}
} // namespace ninfer::distributed
