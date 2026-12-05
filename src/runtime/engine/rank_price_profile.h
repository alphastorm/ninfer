#pragma once

#include "core/device.h"
#include "models/common/speculative/price_profile.h"

namespace ninfer::runtime {
// UUID identifies the physical device even across process-local CUDA ordinals. The
// active SM count can also be restricted independently of device identity.
struct PriceDevice {
    std::span<const char> uuid;
    std::string_view name;
    int major, minor, sm_count;
    std::string_view sync_mode;
};
inline PriceDevice price_device(const DeviceContext& device) {
    const auto& p = device.properties();
    return {p.uuid.bytes, p.name, p.major, p.minor, device.multiprocessor_count(), device.sync_mode()};
}
template<class Plan, class... Transport>
std::string rank_price_profile(const PriceDevice& device, const Plan& plan,
                               const Transport&... transport) {
    return price_profile::digest(device, plan, transport...);
}
} // namespace ninfer::runtime
