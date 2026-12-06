#pragma once

#include "core/device.h"
#include "core/cpu/system.h"
#include "core/price_attestation_io.h"
#include "models/common/speculative/loaded_build.h"
#include "models/common/speculative/price_profile.h"
#include "ninfer/build_info.h"

#include <algorithm>
#include <system_error>

namespace ninfer::runtime {
// UUID identifies the physical device even across process-local CUDA ordinals. The
// active SM count can also be restricted independently of device identity.
struct PriceDevice {
    std::span<const char> uuid;
    std::string_view name;
    int major, minor, sm_count, cuda_driver, cuda_runtime;
    std::string_view sync_mode;
};
template<class Plan, class... Transport>
std::string rank_price_profile(const PriceDevice& device, const Plan& plan,
                               const models::speculative::LoadedBuild& images,
                               const Transport&... transport) {
    if (std::ranges::all_of(device.uuid, [](char byte) { return byte == 0; }))
        throw price_profile::Refusal(SpeculativeCostTableRefusal::UnattestedRank,
                                     "CUDA did not identify the physical GPU");
    return std::string(rank_price_v4) + price_profile::digest(device, plan, images, transport...);
}
template<class Plan, class... Transport>
std::string rank_price_profile(const DeviceContext& device, const Plan& plan,
                               const Transport&... transport) {
    int driver, runtime;
    CUDA_CHECK(cudaDriverGetVersion(&driver));
    CUDA_CHECK(cudaRuntimeGetVersion(&runtime));
    const auto& p = device.properties();
    // Host PLE and hybrid execution use the calling thread's permitted processors.
    const auto topology = [] {
        try {
            return CpuTopology();
        } catch (const std::system_error& error) {
            if (!price_profile::unavailable_probe(error.code())) throw;
            throw price_profile::Refusal(SpeculativeCostTableRefusal::UnattestedRank,
                                         "cannot identify rank CPU placement");
        }
    }();
    return rank_price_profile(PriceDevice{p.uuid.bytes, p.name, p.major, p.minor,
                              device.multiprocessor_count(), driver, runtime, device.sync_mode()},
                              plan, models::speculative::loaded_build(),
                              topology.info(), build_info(), transport...);
}
} // namespace ninfer::runtime
