#pragma once

#include "core/buffer.h"
#include "core/device.h"
#include "models/qwen4/session/durable_transfer.h"

namespace ninfer::models::qwen4 {
struct RankContextBacking {
    RankContextBacking(Device device, std::size_t bytes) : gpu(device, bytes) {}
    DeviceBuffer gpu;
    PinnedHostBuffer host;
};

[[nodiscard]] std::shared_ptr<DurableRank>
make_durable_rank(const DeviceContext&, std::shared_ptr<RankContextBacking>);
} // namespace ninfer::models::qwen4
