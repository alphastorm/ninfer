#pragma once

#include "models/common/context/checkpoint_store.h"
#include "runtime/contract/continuation_checkpoint.h"
#include "runtime/contract/recovery.h"

namespace ninfer::models::qwen4 {
class Session;
struct DurableAdoption {
    context::CheckpointHandle handle;
    runtime::DurablePointRole role;
    runtime::DurablePointOrigin origin;
    runtime::PrefixId prefix;
    runtime::PrefixKey key;
    std::uint32_t frontier;
};

// Prepare, stage, publish and destroy on the Session worker. Only write/fill cross to
// the I/O thread, which must return the owning operation to the worker after they return.
class CheckpointExport {
public:
    CheckpointExport(CheckpointExport&&) noexcept;
    ~CheckpointExport();
    runtime::DurableCheckpointStats write(runtime::ContinuationCheckpointWriter&);
    void cancel() noexcept;
private:
    struct Impl;
    explicit CheckpointExport(std::unique_ptr<Impl>);
    std::unique_ptr<Impl> impl_;
    friend class Session;
};

class CheckpointImport {
public:
    CheckpointImport(CheckpointImport&&) noexcept;
    ~CheckpointImport();
    void fill(const runtime::ContinuationCheckpointReader&);
    // Finish the fallible part of adoption on the worker. No handle is visible yet.
    [[nodiscard]] std::span<const DurableAdoption> stage();
    void cancel() noexcept;
    void abort() noexcept;
private:
    struct Impl;
    explicit CheckpointImport(std::unique_ptr<Impl>);
    std::unique_ptr<Impl> impl_;
    friend class Session;
};
} // namespace ninfer::models::qwen4
