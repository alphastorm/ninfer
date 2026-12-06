#pragma once

// Process-local bounded storage for OpenAI Responses objects and their previous_response_id
// context DAG. Stored contexts are flattened when a continuation is submitted; the bounded session
// key is only an Engine lookup/retention hint and this store owns no Program capability.

#include "serve/request.h"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace ninfer::serve {

struct SessionCheckpointBindings;
struct OpenAIResponseStoreSnapshot;
class CheckpointDAG;

struct OpenAIResponseContextNode {
    std::shared_ptr<const OpenAIResponseContextNode> parent;
    std::vector<ChatTurn> turns;
    std::size_t owned_bytes      = 0;
    std::size_t cumulative_bytes = 0;
    std::size_t cumulative_turns = 0;
};

using OpenAIResponseContext = std::shared_ptr<const OpenAIResponseContextNode>;

OpenAIResponseContext append_openai_response_context(OpenAIResponseContext parent,
                                                     std::vector<ChatTurn> turns);
std::vector<ChatTurn> flatten_openai_response_context(const OpenAIResponseContext& context);

struct StoredOpenAIResponse {
    std::string id;
    std::string session_key;
    nlohmann::json response;
    std::vector<nlohmann::json> input_items;
    OpenAIResponseContext context;
    std::optional<bool> preserve_thinking;
    std::optional<std::string> client_session_sha256;
    std::optional<std::string> previous_response_id;
    // Process-local Engine submission order. Durable publication must use its native epoch.
    std::uint64_t publication_order = 0;
};

class OpenAIResponsesStore {
public:
    OpenAIResponsesStore(std::size_t max_records, std::size_t max_bytes);

    // Only a matching session refreshes LRU recency. Returned immutable records remain valid if
    // another request evicts or deletes their public store entry.
    std::shared_ptr<const StoredOpenAIResponse>
    get_for_session(const std::string& id, const std::optional<std::string>& session);
    using GuardInsert = std::function<std::unique_lock<std::mutex>()>;
    void put(StoredOpenAIResponse response, const GuardInsert& guard_insert = {});
    bool erase_for_session(const std::string& id, const std::optional<std::string>& session);

    // Installed before HTTP admission. Progress notifications run outside the
    // DAG lock; exact native retirement is ordered with restore and publication.
    void bind_checkpoints(SessionCheckpointBindings&);
    using Retire = std::function<void(std::string_view, std::string_view)>;
    void observe_publications(std::function<void()> changed, Retire retire = {}) {
        changed_ = std::move(changed);
        retire_ = std::move(retire);
    }
    using Restore = std::function<void(std::string_view, std::optional<std::string_view>)>;
    void on_miss(Restore restore) { restore_ = std::move(restore); }
    void restore_if_empty(const std::optional<std::string>& session);
    std::shared_ptr<const StoredOpenAIResponse> find_or_restore(const std::string& id,
                                                               const std::optional<std::string>& session);
    void begin_publication(const std::string& session, const std::string& id);
    void end_publication(const std::string& session, const std::string& id) noexcept;

    [[nodiscard]] std::size_t size() const;
    [[nodiscard]] std::size_t bytes() const;

private:
    friend class CheckpointDAG;
    [[nodiscard]] bool has_session(std::string_view session) const;
    struct Entry {
        std::shared_ptr<const StoredOpenAIResponse> response;
        std::list<std::string>::iterator lru;
        std::size_t envelope_bytes = 0;
        bool live = true, replay_only = false;
        std::uint64_t engine_order = 0;
    };

    struct Revision {
        std::uint64_t version = 0;
        std::size_t guards = 0;
        // True if LRU discarded the row before its native acknowledgement finished.
        std::unordered_map<std::string, bool> publishing;
    };
    void prune_locked(const std::string& session);
    void changed_locked(const StoredOpenAIResponse&);
    const Entry* latest_locked(std::string_view) const;
    std::optional<OpenAIResponseStoreSnapshot> snapshot_locked(std::string_view) const;
    void insert_locked(std::shared_ptr<const StoredOpenAIResponse>, std::size_t, bool live = true,
                       bool replay_only = false, std::uint64_t historical_engine_order = 0);
    void swap_records(OpenAIResponsesStore&) noexcept;
    std::unordered_map<std::string, Revision> revisions_;
    std::function<void()> changed_;
    Retire retire_;
    Restore restore_;
    void retain_context_locked(const OpenAIResponseContext& context);
    void release_context_locked(const OpenAIResponseContext& context);
    void retire_evicted_locked(const StoredOpenAIResponse&);
    void erase_locked(const std::string& id, bool evicted = false);

    std::size_t max_records_ = 0;
    std::size_t max_bytes_   = 0;
    mutable std::mutex mutex_;
    std::unordered_map<std::string, Entry> records_;
    std::list<std::string> lru_;
    std::unordered_map<const OpenAIResponseContextNode*, std::size_t> live_context_references_;
    std::size_t current_bytes_ = 0;
};

} // namespace ninfer::serve
