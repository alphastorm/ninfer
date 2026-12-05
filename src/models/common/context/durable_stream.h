#pragma once

#include "models/common/context/durable_internal.h"

namespace ninfer::models::context::durable {
// One visibility pattern per (pool, committed coverage), shared across records.
struct StreamRecord {
    std::uint32_t index;
    std::uint32_t pool; // UINT32_MAX for a StateImage
    std::uint64_t offset, bytes;
    std::size_t pattern;
};
struct Streams {
    Streams(const runtime::DurableCheckpointSet&, const runtime::DurableNativeLayout&, StateRuns);
    std::vector<std::vector<StreamRecord>> files;
    std::vector<std::vector<ByteRun>> patterns;
};
using Bindings = std::vector<std::vector<ContextRecordBinding>>;
void read_payloads(const runtime::DurableCheckpointSet&, const Streams&, const runtime::ContinuationCheckpointReader&,
                   std::span<std::byte> window, RecordTransfer* = nullptr, const Bindings* = nullptr,
                   std::stop_token = {});
void write_payloads(runtime::DurableCheckpointSet&, const Streams&, runtime::ContinuationCheckpointWriter&,
                    std::span<std::byte> window, RecordTransfer&, const Bindings&);
} // namespace ninfer::models::context::durable
