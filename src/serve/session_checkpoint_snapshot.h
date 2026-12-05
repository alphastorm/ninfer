#pragma once

#include "serve/openai_responses_store.h"

#include <span>

namespace ninfer::serve {

// Ephemeral view of the scoped Responses store, not a second table of addressable responses.
struct OpenAIResponseStoreSnapshot {
    std::string client_session_sha256;
    std::string latest_response_id;
    std::vector<StoredOpenAIResponse> records; // ascending publication order
    bool replay_only = false;
};

struct ResponseSnapshotLimits {
    std::size_t bytes;
    std::size_t records = 65'536;
    std::size_t contexts = 65'536;
    std::size_t turns = 262'144;
};

[[nodiscard]] std::vector<std::uint8_t>
encode_response_store_snapshot(const OpenAIResponseStoreSnapshot&, ResponseSnapshotLimits);
// Throws CheckpointFailure for malformed or oversized data, not for allocation errors.
[[nodiscard]] OpenAIResponseStoreSnapshot
decode_response_store_snapshot(std::span<const std::byte>, ResponseSnapshotLimits);

} // namespace ninfer::serve
