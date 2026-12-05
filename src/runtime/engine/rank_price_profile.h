#pragma once

#include "core/device.h"
#include "models/common/speculative/price_profile.h"

namespace ninfer::runtime {
// UUID identifies the physical device even across process-local CUDA ordinals. The
// active SM count can also be restricted independently of device identity.
template<class Plan, class... Transport>
std::string rank_price_profile(const DeviceContext& device, const Plan& plan,
                               const Transport&... transport) {
    const auto& p = device.properties();
    return price_profile::digest(std::span(p.uuid.bytes), std::string_view(p.name), p.major,
                                 p.minor, device.multiprocessor_count(),
                                 std::string_view(device.sync_mode()), plan, transport...);
}
} // namespace ninfer::runtime
