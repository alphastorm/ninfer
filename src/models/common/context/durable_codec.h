#pragma once

#include "models/common/context/directory.h"
#include "models/common/context/prefix.h"
#include "runtime/contract/continuation_checkpoint.h"

#include <stdexcept>
#include <stop_token>

namespace ninfer::models::context::durable {
class Error : public std::invalid_argument {
public:
    Error(runtime::DurableReason code, const char* message) : std::invalid_argument(message), reason(code) {}
    runtime::DurableReason reason;
};

struct ByteRun {
    std::uint64_t offset, bytes;
    // Derived from the loaded layout, never supplied by the checkpoint.
    std::uint16_t finite_exponent_mask = 0;
    bool operator==(const ByteRun&) const = default;
};
using StateRuns = std::vector<std::vector<ByteRun>>;
struct SourcePoint {
    runtime::DurablePoint metadata;
    StateId state;
    PrefixId identity;
    std::span<const HistoryPrefix> histories;
    std::vector<ByteRun> state_runs;
};

// Each call retires all consumers of its supplied buffer before returning or throwing.
// Implementations can resolve only rank-local bindings captured under an address borrow.
class RecordTransfer {
public:
    virtual ~RecordTransfer() = default;
    virtual void read(ContextRecordBinding, std::uint64_t offset, std::span<std::byte>) = 0;
    virtual std::span<std::byte> host_destination(ContextRecordBinding) = 0;
};

void finalize_layout(runtime::DurableNativeLayout&);
std::vector<std::uint8_t> encode(const runtime::DurableCheckpointSet&);
runtime::DurableCheckpointSet decode(std::span<const std::byte>, const runtime::DurableLimits&);
runtime::DurableCheckpointSet read_index(const runtime::ContinuationCheckpointReader&, const runtime::DurableLimits&);
void validate(const runtime::DurableCheckpointSet&, const runtime::DurableNativeLayout&, const runtime::DurableLimits&);
void validate_identities(const runtime::DurableCheckpointSet&, std::uint32_t trusted_domain);
void validate_payloads(const runtime::DurableCheckpointSet&, const runtime::ContinuationCheckpointReader&,
                       const runtime::DurableNativeLayout&, const StateRuns&, std::span<std::byte> staging);

// Prepare/retire on the directory worker; write off-worker. No live directory lookups in write.
class ExportPlan {
public:
    struct Impl;
    explicit ExportPlan(std::unique_ptr<Impl>);
    ExportPlan(ExportPlan&&) noexcept;
    ~ExportPlan();
    const runtime::DurableCheckpointSet& set() const;
    runtime::DurableCheckpointStats write(RecordTransfer&, runtime::ContinuationCheckpointWriter&, std::span<std::byte> staging);
private:
    std::unique_ptr<Impl> impl_;
};
ExportPlan prepare_export(ContextDirectory&, const PrefixStore&, const runtime::DurableNativeLayout&,
                          std::span<const SourcePoint>, ContextMemory preferred, const runtime::DurableLimits&);

struct ImportedPoint {
    ImportedPoint() = default;
    ImportedPoint(ImportedPoint&&) noexcept;
    ~ImportedPoint();
    StateId image;
    std::vector<HistoryPrefix> histories;
    PrefixRef identity;
private:
    StateDirectory* owner_ = nullptr;
    friend class ImportPlan;
};

// Owns all provisional references. Destruction before finish releases every private object.
// fill is off-worker; finish/destruction are serialized with directory access on the worker.
class ImportPlan {
public:
    struct Impl;
    explicit ImportPlan(std::unique_ptr<Impl>);
    ImportPlan(ImportPlan&&) noexcept;
    ~ImportPlan();
    void fill(const runtime::ContinuationCheckpointReader&, RecordTransfer&, std::span<std::byte> staging,
              std::stop_token = {});
    std::vector<ImportedPoint> finish();
private:
    std::unique_ptr<Impl> impl_;
};
ImportPlan prepare_import(ContextDirectory&, PrefixStore&, std::uint32_t trusted_domain,
                          runtime::DurableCheckpointSet, const runtime::DurableNativeLayout&,
                          StateRuns, const runtime::DurableLimits&);
} // namespace ninfer::models::context::durable
