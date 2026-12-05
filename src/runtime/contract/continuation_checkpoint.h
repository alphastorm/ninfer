#pragma once

#include "runtime/contract/durable_checkpoint_set.h"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace ninfer::runtime {

enum class DurableReason : std::uint8_t {
    None,
    StoreDisabled,
    CacheDisabled,
    NoSessionRecords,
    EmptyTag,
    SessionNotIndexed,
    TransactionBusy,
    TagMismatch,
    StalePublication,
    StaleRevision,
    UnsupportedCodec,
    IncompatibleSchema,
    FingerprintMismatch,
    OriginRequired,
    OriginKeyUnavailable,
    OriginMacMismatch,
    InvalidManifest,
    InvalidIndex,
    PayloadSizeMismatch,
    PayloadDigestMismatch,
    MetadataLimit,
    StagingLimit,
    Capacity,
    Quota,
    ForeignSessionCollision,
    RequiredResponseMissing,
    IoUnavailable,
    DurabilityUnsupported,
    Cancelled
};

// Single spelling authority for bounded diagnostics and K7 receipts. "unknown" diagnoses an
// invalid enum value; it is not an additional wire reason and MUST NOT enter a valid receipt.
[[nodiscard]] constexpr std::string_view durable_reason_name(DurableReason reason) noexcept {
    switch (reason) {
    case DurableReason::None: return "none";
    case DurableReason::StoreDisabled: return "store_disabled";
    case DurableReason::CacheDisabled: return "cache_disabled";
    case DurableReason::NoSessionRecords: return "no_session_records";
    case DurableReason::EmptyTag: return "empty_tag";
    case DurableReason::SessionNotIndexed: return "session_not_indexed";
    case DurableReason::TransactionBusy: return "transaction_busy";
    case DurableReason::TagMismatch: return "tag_mismatch";
    case DurableReason::StalePublication: return "stale_publication";
    case DurableReason::StaleRevision: return "stale_revision";
    case DurableReason::UnsupportedCodec: return "unsupported_codec";
    case DurableReason::IncompatibleSchema: return "incompatible_schema";
    case DurableReason::FingerprintMismatch: return "fingerprint_mismatch";
    case DurableReason::OriginRequired: return "origin_required";
    case DurableReason::OriginKeyUnavailable: return "origin_key_unavailable";
    case DurableReason::OriginMacMismatch: return "origin_mac_mismatch";
    case DurableReason::InvalidManifest: return "invalid_manifest";
    case DurableReason::InvalidIndex: return "invalid_index";
    case DurableReason::PayloadSizeMismatch: return "payload_size_mismatch";
    case DurableReason::PayloadDigestMismatch: return "payload_digest_mismatch";
    case DurableReason::MetadataLimit: return "metadata_limit";
    case DurableReason::StagingLimit: return "staging_limit";
    case DurableReason::Capacity: return "capacity";
    case DurableReason::Quota: return "quota";
    case DurableReason::ForeignSessionCollision: return "foreign_session_collision";
    case DurableReason::RequiredResponseMissing: return "required_response_missing";
    case DurableReason::IoUnavailable: return "io_unavailable";
    case DurableReason::DurabilityUnsupported: return "durability_unsupported";
    case DurableReason::Cancelled: return "cancelled";
    }
    return "unknown";
}

struct DurableLimits {
    std::uint64_t staging_bytes = 256ULL << 20;
    std::uint64_t write_buffer_bytes = 6ULL << 30;
    std::uint64_t manifest_bytes = kDurableManifestMaxBytes;
    std::uint32_t max_files = kDurableMaxFiles;
    std::uint32_t max_points = kDurableMaxPoints;
};

class ContinuationCheckpointWriter {
public:
    virtual ~ContinuationCheckpointWriter()                   = default;
    // The writer owns any accepted bytes before returning. Offsets are contiguous for each
    // path. An empty pool is one (offset=0,total_bytes=0,bytes={}) write.
    virtual bool write_file(std::string_view path, std::uint64_t offset, std::uint64_t total_bytes,
                            std::span<const std::byte> bytes, std::uint32_t alignment) = 0;
    // Drain accepted writes and refuse incomplete or failed payloads before publication.
    [[nodiscard]] virtual bool finish() = 0;
};

class ContinuationCheckpointReader {
public:
    virtual ~ContinuationCheckpointReader() = default;
    [[nodiscard]] virtual std::optional<std::uint64_t> file_size(std::string_view path) const = 0;
    [[nodiscard]] virtual std::optional<DurablePayload>
    file_descriptor(std::string_view path) const = 0;
    // All accesses to destination have retired when this returns (including on error).
    // An empty file is consumed with one empty read at offset 0.
    virtual bool read_file(std::string_view path, std::uint64_t offset,
                           std::span<std::byte> destination) const                            = 0;
    // Import may commit only after every declared engine payload was consumed and verified.
    [[nodiscard]] virtual bool verify_complete() const = 0;
    // Distinguish retryable payload I/O failure from verified integrity failure.
    [[nodiscard]] virtual DurableReason failure_reason() const noexcept = 0;
    // Fresh verification state over the same immutable, generation-pinned descriptors.
    [[nodiscard]] virtual std::shared_ptr<const ContinuationCheckpointReader>
    fresh_reader() const = 0;
};


} // namespace ninfer::runtime
