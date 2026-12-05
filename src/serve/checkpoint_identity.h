#pragma once

#include "core/sha256.h"
#include "runtime/contract/continuation_checkpoint.h"

#include <nlohmann/json.hpp>
#include <algorithm>
#include <initializer_list>
#include <stdexcept>
#include <system_error>

namespace ninfer::serve {

inline constexpr std::string_view kResponseStoreSnapshotCodec = "ninfer-responses-cbor/1";

class CheckpointFailure : public std::runtime_error {
public:
    CheckpointFailure(runtime::DurableReason reason, const char* label)
        : std::runtime_error(label), reason(reason) {}
    const runtime::DurableReason reason;
};

[[nodiscard]] runtime::DurableReason checkpoint_io_reason(const std::error_code&) noexcept;
[[nodiscard]] bool checkpoint_integrity_failure(runtime::DurableReason) noexcept;
[[nodiscard]] bool checkpoint_digest(std::string_view, std::size_t length = 64) noexcept;
[[nodiscard]] bool checkpoint_response_id(std::string_view) noexcept;
[[nodiscard]] std::string checkpoint_sha256(std::span<const std::byte>);
[[nodiscard]] crypto::Sha256Digest derive_checkpoint_origin_key(std::string_view bearer);
[[nodiscard]] std::string checkpoint_manifest_mac(const crypto::Sha256Digest&, std::string_view bytes);
[[nodiscard]] bool checkpoint_mac_matches(const crypto::Sha256Digest&, std::string_view bytes,
                                          std::string_view mac);
[[nodiscard]] bool checkpoint_legacy_envelope(std::string_view bounded_bytes) noexcept;
[[nodiscard]] nlohmann::json parse_canonical_checkpoint_json(std::string_view bounded_bytes);

[[nodiscard]] inline bool checkpoint_keys(const nlohmann::json& value,
                                          std::initializer_list<std::string_view> keys) {
    return value.is_object() && value.size() == keys.size() &&
           std::all_of(keys.begin(), keys.end(), [&](auto key) { return value.contains(key); });
}

// Cache the one authoritative identity assembled from the finalized providers, never from disk.
class CheckpointIdentity {
public:
    explicit CheckpointIdentity(runtime::RuntimeFingerprintV2 effective);
    [[nodiscard]] const runtime::RuntimeFingerprintV2& runtime() const noexcept { return value_; }
    [[nodiscard]] const nlohmann::json& json() const noexcept { return json_; }

private:
    runtime::RuntimeFingerprintV2 value_;
    nlohmann::json json_;
};

} // namespace ninfer::serve
