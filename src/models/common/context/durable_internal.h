#pragma once
#include "models/common/context/durable_codec.h"

namespace ninfer::models::context::durable {
inline void require(bool valid, const char* why, runtime::DurableReason reason = runtime::DurableReason::InvalidIndex) {
    if (!valid) throw Error(reason, why);
}
inline std::uint64_t metadata_limit(const runtime::DurableLimits& limits) {
    return std::min(limits.manifest_bytes, runtime::kDurableManifestMaxBytes);
}
runtime::DurableIdentity capture_identity(const PrefixStore&, PrefixId, std::uint64_t& remaining);
PrefixRef rebuild_identity(PrefixStore&, std::uint32_t domain, const runtime::DurableIdentity&);
void validate_tables(const runtime::DurableCheckpointSet&, const runtime::DurableLimits&);
std::vector<std::size_t> payload_hash_offsets(std::span<const std::uint8_t>,const runtime::DurableLimits&);
} // namespace ninfer::models::context::durable
