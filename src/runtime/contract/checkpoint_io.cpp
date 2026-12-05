#include "runtime/contract/checkpoint_io.h"

#include <stdexcept>

namespace ninfer::runtime {

void validate_checkpoint_reads(std::uint64_t file_bytes,
                               std::span<const ContinuationCheckpointReadRequest> requests) {
    if (requests.empty()) throw std::invalid_argument("empty checkpoint read batch");
    for (const auto& request : requests) {
        if (request.destination.empty() || request.file_offset > file_bytes ||
            request.destination.size() > file_bytes - request.file_offset)
            throw std::invalid_argument("checkpoint read exceeds file");
    }
}

} // namespace ninfer::runtime
