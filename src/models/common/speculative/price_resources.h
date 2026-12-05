#pragma once

#include "core/cpu/system.h"

#include <string>

namespace ninfer::models::speculative {

struct DiskPriceFile {
    std::uint32_t device_major, device_minor;
    std::string volume_uuid;
    std::size_t memory_alignment, offset_alignment;
};

// Observations of the materialized program; no CPU team and no disk reads are
// distinct from a team with no optional ISA or a disk whose identity is unknown.
struct PriceResources {
    std::optional<CpuFeatures> worker_features;
    std::vector<DiskPriceFile> disk_files;
};
} // namespace ninfer::models::speculative
