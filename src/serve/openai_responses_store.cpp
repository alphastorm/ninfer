#include "serve/openai_responses_store.h"

#include "serve/credential_compare.h"
#include "serve/session_checkpoint_service.h"

#include <algorithm>
#include <limits>
#include <set>
#include <stdexcept>
#include <utility>

namespace ninfer::serve {
namespace {

bool session_matches(const std::optional<std::string>& stored,
                     const std::optional<std::string>& presented) noexcept {
    return stored.has_value() == presented.has_value() &&
           (!stored || credential_equal(*stored, *presented));
}

bool owns(const StoredOpenAIResponse& record, std::string_view session) noexcept {
    return record.client_session_sha256 && credential_equal(*record.client_session_sha256, session);
}

std::size_t estimate_turn_bytes(const ChatTurn& turn) {
    std::size_t bytes = sizeof(ChatTurn) + turn.tool_call_id.size() + turn.reasoning_content.size();
    bytes += turn.content_boundaries.size() * sizeof(MessageContentBoundary);
    if (turn.tool_result_name) { bytes += turn.tool_result_name->size(); }
    for (const ContentPart& part : turn.content) {
        bytes += sizeof(ContentPart) + part.text.size() + part.type_raw.size() +
                 part.source.value.size() + part.source.media_type.size() +
                 part.source.bytes.size();
    }
    for (const ToolCall& call : turn.tool_calls) {
        bytes += sizeof(ToolCall) + call.id.size() + call.name.size() + call.arguments_json.size();
    }
    return bytes;
}

std::size_t record_envelope_bytes(const StoredOpenAIResponse& record) {
    std::size_t bytes = sizeof(StoredOpenAIResponse) + record.id.size() +
                        record.session_key.size() + record.response.dump().size();
    if (record.client_session_sha256) bytes += record.client_session_sha256->size();
    if (record.previous_response_id) bytes += record.previous_response_id->size();
    for (const nlohmann::json& item : record.input_items) {
        bytes += sizeof(nlohmann::json) + item.dump().size();
    }
    return bytes;
}

std::size_t checked_add(std::size_t left, std::size_t right, const char* label) {
    if (right > std::numeric_limits<std::size_t>::max() - left) {
        throw std::overflow_error(label);
    }
    return left + right;
}

[[noreturn]] void throw_store_capacity() {
    ApiError error;
    error.status  = 500;
    error.type    = "server_error";
    error.code    = "response_store_capacity_exceeded";
    error.message = "response exceeds the configured local response store capacity";
    throw ApiException(std::move(error));
}

} // namespace

OpenAIResponseContext append_openai_response_context(OpenAIResponseContext parent,
                                                     std::vector<ChatTurn> turns) {
    auto node         = std::make_shared<OpenAIResponseContextNode>();
    node->parent      = std::move(parent);
    node->turns       = std::move(turns);
    node->owned_bytes = sizeof(OpenAIResponseContextNode);
    for (const ChatTurn& turn : node->turns) { node->owned_bytes += estimate_turn_bytes(turn); }
    node->cumulative_bytes =
        checked_add(node->owned_bytes, node->parent ? node->parent->cumulative_bytes : 0,
                    "response context byte accounting overflowed");
    node->cumulative_turns =
        checked_add(node->turns.size(), node->parent ? node->parent->cumulative_turns : 0,
                    "response context turn accounting overflowed");
    return node;
}

std::vector<ChatTurn> flatten_openai_response_context(const OpenAIResponseContext& context) {
    std::vector<const OpenAIResponseContextNode*> nodes;
    for (OpenAIResponseContext node = context; node != nullptr; node = node->parent) {
        nodes.push_back(node.get());
    }
    std::vector<ChatTurn> turns;
    turns.reserve(context ? context->cumulative_turns : 0);
    for (auto it = nodes.rbegin(); it != nodes.rend(); ++it) {
        turns.insert(turns.end(), (*it)->turns.begin(), (*it)->turns.end());
    }
    return turns;
}

OpenAIResponsesStore::OpenAIResponsesStore(std::size_t max_records, std::size_t max_bytes)
    : max_records_(max_records), max_bytes_(max_bytes) {
    if (max_records_ == 0 || max_bytes_ == 0) {
        throw std::invalid_argument("response store limits must be positive");
    }
}

std::shared_ptr<const StoredOpenAIResponse> OpenAIResponsesStore::get_for_session(
    const std::string& id, const std::optional<std::string>& session) {
    std::lock_guard lock(mutex_);
    const auto found = records_.find(id);
    if (found == records_.end() || !session_matches(found->second.response->client_session_sha256, session)) return {};
    lru_.splice(lru_.begin(), lru_, found->second.lru);
    return found->second.response;
}

void OpenAIResponsesStore::put(StoredOpenAIResponse response, const GuardInsert& guard_insert) {
    if (response.id.empty() || response.session_key.empty() ||
        response.session_key.size() > kMaximumContextCacheSessionKeyBytes ||
        !response.response.is_object()) {
        throw std::invalid_argument(
            "stored response must have an id, bounded session key and object body");
    }
    const std::size_t envelope_bytes = record_envelope_bytes(response);
    const std::size_t context_bytes  = response.context ? response.context->cumulative_bytes : 0;
    if (envelope_bytes > max_bytes_ || context_bytes > max_bytes_ - envelope_bytes) {
        throw_store_capacity();
    }

    auto owned = std::make_shared<const StoredOpenAIResponse>(std::move(response));
    std::unique_lock lock(mutex_);
    if (records_.contains(owned->id)) {
        throw std::logic_error("duplicate response id in response store");
    }
    {
        auto guard = guard_insert ? guard_insert() : std::unique_lock<std::mutex>{};
        insert_locked(owned, envelope_bytes);
        changed_locked(*owned);
    }
    while (records_.size() > max_records_ || current_bytes_ > max_bytes_) {
        // The new entry fits alone and is at the front.
        erase_locked(lru_.back(), true);
    }
    lock.unlock();
    if (changed_) changed_();
}

void OpenAIResponsesStore::insert_locked(std::shared_ptr<const StoredOpenAIResponse> owned,
                                         std::size_t envelope_bytes, bool live, bool replay_only,
                                         std::uint64_t historical_engine_order) {
    lru_.push_front(owned->id);
    try {
        records_.emplace(owned->id, Entry{owned, lru_.begin(), envelope_bytes, live, replay_only,
            live ? owned->publication_order : historical_engine_order});
    } catch (...) {
        lru_.pop_front();
        throw;
    }
    bool envelope_accounted = false;
    try {
        current_bytes_     = checked_add(current_bytes_, envelope_bytes,
                                         "response store byte accounting overflowed");
        envelope_accounted = true;
        retain_context_locked(owned->context);
    } catch (...) {
        if (envelope_accounted) { current_bytes_ -= envelope_bytes; }
        records_.erase(owned->id);
        lru_.pop_front();
        throw;
    }

}

bool OpenAIResponsesStore::erase_for_session(const std::string& id, const std::optional<std::string>& session) {
    std::unique_lock lock(mutex_);
    const auto found = records_.find(id);
    if (found == records_.end() || !session_matches(found->second.response->client_session_sha256, session)) return false;
    erase_locked(id);
    lock.unlock();
    if (changed_) changed_();
    return true;
}

std::size_t OpenAIResponsesStore::size() const {
    std::lock_guard lock(mutex_);
    return records_.size();
}

std::size_t OpenAIResponsesStore::bytes() const {
    std::lock_guard lock(mutex_);
    return current_bytes_;
}

void OpenAIResponsesStore::retain_context_locked(const OpenAIResponseContext& context) {
    if (!context) { return; }
    const auto root = live_context_references_.find(context.get());
    if (root != live_context_references_.end()) {
        if (root->second == std::numeric_limits<std::size_t>::max()) {
            throw std::overflow_error("response context reference count overflowed");
        }
        ++root->second;
        return;
    }

    std::vector<OpenAIResponseContext> new_nodes;
    OpenAIResponseContext cursor = context;
    while (cursor && !live_context_references_.contains(cursor.get())) {
        new_nodes.push_back(cursor);
        cursor = cursor->parent;
    }

    std::size_t inserted         = 0;
    const auto rollback_inserted = [&] {
        while (inserted != 0) {
            --inserted;
            current_bytes_ -= new_nodes[inserted]->owned_bytes;
            live_context_references_.erase(new_nodes[inserted].get());
        }
    };
    try {
        for (const OpenAIResponseContext& node : new_nodes) {
            const std::size_t next_bytes = checked_add(current_bytes_, node->owned_bytes,
                                                       "response store byte accounting overflowed");
            const auto [entry, added]    = live_context_references_.emplace(node.get(), 1);
            (void)entry;
            if (!added) { throw std::logic_error("response context activation raced itself"); }
            current_bytes_ = next_bytes;
            ++inserted;
        }
    } catch (...) {
        rollback_inserted();
        throw;
    }

    if (cursor) {
        const auto existing = live_context_references_.find(cursor.get());
        if (existing == live_context_references_.end()) {
            rollback_inserted();
            throw std::logic_error("response context activation lost its live parent");
        }
        if (existing->second == std::numeric_limits<std::size_t>::max()) {
            rollback_inserted();
            throw std::overflow_error("response context reference count overflowed");
        }
        ++existing->second;
    }
}

void OpenAIResponsesStore::release_context_locked(const OpenAIResponseContext& context) {
    for (OpenAIResponseContext node = context; node != nullptr; node = node->parent) {
        const auto found = live_context_references_.find(node.get());
        if (found == live_context_references_.end() || found->second == 0) {
            throw std::logic_error("response context release lost its live node");
        }
        if (found->second != 1) {
            --found->second;
            return;
        }
        if (current_bytes_ < node->owned_bytes) {
            throw std::logic_error("response context byte accounting underflowed");
        }
        current_bytes_ -= node->owned_bytes;
        live_context_references_.erase(found);
    }
}

void OpenAIResponsesStore::retire_evicted_locked(const StoredOpenAIResponse& row) {
    const auto& session = *row.client_session_sha256;
    if (auto state = revisions_.find(session); state != revisions_.end()) {
        auto pending = state->second.publishing.find(row.id);
        if (pending != state->second.publishing.end()) {
            pending->second = true;
            return;
        }
    }
    // Exact Engine Control, never a proof read or a save. Holding the DAG
    // lock excludes a same-ID reimport until the discarded name is settled.
    retire_(session, row.id);
}

void OpenAIResponsesStore::erase_locked(const std::string& id, bool evicted) {
    const auto found = records_.find(id);
    if (found == records_.end()) { return; }
    if (current_bytes_ < found->second.envelope_bytes) {
        throw std::logic_error("response envelope byte accounting underflowed");
    }
    if (evicted && retire_ && !found->second.replay_only && found->second.response->client_session_sha256)
        retire_evicted_locked(*found->second.response);
    current_bytes_ -= found->second.envelope_bytes;
    changed_locked(*found->second.response);
    release_context_locked(found->second.response->context);
    lru_.erase(found->second.lru);
    records_.erase(found);
}

void OpenAIResponsesStore::changed_locked(const StoredOpenAIResponse& record) {
    if (!revisions_.empty() && record.client_session_sha256) {
        auto it = revisions_.find(*record.client_session_sha256);
        if (it != revisions_.end()) ++it->second.version;
    }
}

void OpenAIResponsesStore::prune_locked(const std::string& session) {
    const auto it = revisions_.find(session);
    if (!it->second.guards && it->second.publishing.empty()) revisions_.erase(it);
}

void OpenAIResponsesStore::begin_publication(const std::string& session, const std::string& id) {
    std::lock_guard lock(mutex_);
    auto& state = revisions_[session];
    try {
        if (!state.publishing.emplace(id, false).second) throw std::logic_error("duplicate publication");
    } catch (...) {
        prune_locked(session);
        throw;
    }
    ++state.version;
}

void OpenAIResponsesStore::end_publication(const std::string& session, const std::string& id) noexcept {
    {
        std::lock_guard lock(mutex_);
        auto& state = revisions_.at(session);
        auto pending = state.publishing.find(id);
        if (pending->second) retire_(session, id);
        state.publishing.erase(pending);
        ++state.version;
        prune_locked(session);
    }
    if (changed_) changed_();
}

namespace {
auto order_of(const auto& e) { return std::pair{e.live, e.response->publication_order}; }
}

const OpenAIResponsesStore::Entry* OpenAIResponsesStore::latest_locked(std::string_view session) const {
    const Entry* newest = nullptr;
    for (const auto& [id, e] : records_)
        if (owns(*e.response, session) && (!newest || order_of(e) > order_of(*newest)))
            newest = &e;
    return newest;
}

bool OpenAIResponsesStore::has_session(std::string_view session) const {
    std::lock_guard lock(mutex_);
    return latest_locked(session) != nullptr;
}

void OpenAIResponsesStore::restore_if_empty(const std::optional<std::string>& session) {
    if (restore_ && session && !has_session(*session)) restore_(*session, std::nullopt);
}

std::shared_ptr<const StoredOpenAIResponse> OpenAIResponsesStore::find_or_restore(
    const std::string& id, const std::optional<std::string>& session) {
    auto record = get_for_session(id, session);
    if (record || !restore_ || !session) return record;
    restore_(*session, id);
    return get_for_session(id, session);
}

std::optional<OpenAIResponseStoreSnapshot> OpenAIResponsesStore::snapshot_locked(std::string_view session) const {
    std::vector<const Entry*> sorted;
    for (const auto& [id, e] : records_)
        if (owns(*e.response, session)) sorted.push_back(&e);
    if (sorted.empty()) return {};
    std::ranges::sort(sorted, {}, [](auto e) { return order_of(*e); });
    OpenAIResponseStoreSnapshot snapshot{std::string(session), sorted.back()->response->id, {},
                                          sorted.back()->replay_only};
    snapshot.records.reserve(sorted.size());
    for (const auto* e : sorted) {
        snapshot.records.push_back(*e->response);
        snapshot.records.back().publication_order = snapshot.records.size();
    }
    return snapshot;
}

void OpenAIResponsesStore::swap_records(OpenAIResponsesStore& other) noexcept {
    records_.swap(other.records_);
    lru_.swap(other.lru_);
    live_context_references_.swap(other.live_context_references_);
    std::swap(current_bytes_, other.current_bytes_);
}

// A revision exists only while guarded or publishing. Stage the target alone;
// unrelated traffic can still complete while disk/native work runs unlocked.
class CheckpointDAG final : public CheckpointResponsesRestore, public CheckpointResponsesDelete {
    using Reason = runtime::DurableReason;
    using Import = runtime::DurableImportState;
    using Export = runtime::DurableExportState;
    OpenAIResponsesStore& store_;
    const std::string session_, id_;
    std::uint64_t version_;
    OpenAIResponsesStore target_;

    Reason check_locked() const {
        const auto& revision = store_.revisions_.at(session_);
        if (!revision.publishing.empty()) return Reason::TransactionBusy;
        if (revision.version != version_) return Reason::StaleRevision;
        return Reason::None;
    }

    Reason stage_locked(OpenAIResponseStoreSnapshot snapshot, bool deleting) {
        if (!credential_equal(snapshot.client_session_sha256, session_)) return Reason::ForeignSessionCollision;
        for (auto& r : snapshot.records) {
            const auto found = store_.records_.find(r.id);
            if (found != store_.records_.end() && !owns(*found->second.response, session_))
                return Reason::ForeignSessionCollision;
            // DELETE assigns a merged DAG order, but an actual local submission
            // keeps its independent Engine order for completed-turn notifications.
            const auto engine_order = deleting && found != store_.records_.end() ? found->second.engine_order : 0;
            const auto bytes = record_envelope_bytes(r);
            target_.insert_locked(std::make_shared<const StoredOpenAIResponse>(std::move(r)),
                                  bytes, false, false, engine_order);
        }
        return Reason::None;
    }

    // Prebuild all maps, shared-context accounting and recency before touching
    // native authority or the disk pointer. Nothing fallible follows a successful commit.
    Reason replacement_locked(OpenAIResponsesStore& next, bool replay) {
        const auto copy = [&](const auto& e, bool is_replay) {
            next.insert_locked(e.response, e.envelope_bytes, e.live, is_replay, e.engine_order);
        };
        for (auto i = store_.lru_.rbegin(); i != store_.lru_.rend(); ++i) {
            const auto& e = store_.records_.at(*i);
            if (!owns(*e.response, session_)) {
                if (target_.records_.contains(*i)) return Reason::ForeignSessionCollision;
                copy(e, e.replay_only);
            }
        }
        for (auto i = target_.lru_.rbegin(); i != target_.lru_.rend(); ++i)
            copy(target_.records_.at(*i), replay);
        return next.current_bytes_ > next.max_bytes_ || next.records_.size() > next.max_records_
            ? Reason::Capacity : Reason::None;
    }

    void adopt_locked(OpenAIResponsesStore& next) noexcept {
        store_.swap_records(next);
        ++store_.revisions_.at(session_).version;
    }

public:
    CheckpointDAG(OpenAIResponsesStore& store, std::string_view session, std::string_view id = {})
        : store_(store), session_(session), id_(id), target_(store.max_records_, store.max_bytes_) {
        std::lock_guard lock(store_.mutex_);
        auto& state = store_.revisions_[session_];
        version_ = state.version;
        ++state.guards;
    }
    ~CheckpointDAG() override {
        std::lock_guard lock(store_.mutex_);
        --store_.revisions_.at(session_).guards;
        store_.prune_locked(session_);
    }
    runtime::DurableImportResult commit(OpenAIResponseStoreSnapshot snapshot, runtime::DurableEngineImport* native) override {
        std::lock_guard lock(store_.mutex_);
        if (auto r = check_locked(); r != Reason::None) return {Import::Unavailable, r};
        const auto latest = store_.latest_locked(session_);
        const bool replay = snapshot.replay_only;
        if (latest && latest->response->id != snapshot.latest_response_id) {
            if (!replay) return {Import::IdentityMismatch, Reason::StaleRevision};
            // A GET can keep an older replay row hotter than its endpoint.
            // Accept only replay survivors in the authenticated order. The
            // membership check below still rejects any extra local row.
            std::uint64_t prior = 0;
            for (const auto& r : snapshot.records) {
                const auto found = store_.records_.find(r.id);
                if (found == store_.records_.end()) continue;
                const auto& e = found->second;
                if (!e.replay_only || e.response->publication_order <= prior)
                    return {Import::IdentityMismatch, Reason::StaleRevision};
                prior = e.response->publication_order;
            }
        }
        if (auto r = stage_locked(std::move(snapshot), false); r != Reason::None)
            return {Import::IdentityMismatch, r};
        for (const auto& [id, e] : store_.records_)
            if (owns(*e.response, session_) && !target_.records_.contains(id))
                return {Import::IdentityMismatch, Reason::StaleRevision};
        OpenAIResponsesStore next(store_.max_records_, store_.max_bytes_);
        if (auto r = replacement_locked(next, replay); r != Reason::None)
            return {r == Reason::Capacity ? Import::CapacityRefused : Import::IdentityMismatch, r};
        auto result = native ? native->commit() : runtime::DurableImportResult{Import::Imported, Reason::None};
        if (result.state == Import::Imported && result.reason == Reason::None) adopt_locked(next);
        return result;
    }

    CheckpointDeletePreparation prepare(const OpenAIResponseStoreSnapshot* disk) override {
        std::lock_guard lock(store_.mutex_);
        if (auto r = check_locked(); r != Reason::None) return {.reason = r};
        if (disk && !credential_equal(disk->client_session_sha256, session_)) return {.reason = Reason::ForeignSessionCollision};
        const auto found = store_.records_.find(id_);
        if (found != store_.records_.end() && !owns(*found->second.response, session_)) return {};
        if (found == store_.records_.end() && (!disk ||
            std::ranges::find(disk->records, id_, &StoredOpenAIResponse::id) == disk->records.end())) return {};
        auto live = store_.snapshot_locked(session_);
        OpenAIResponseStoreSnapshot survivors{session_, {}, {}};
        // Merge at common immutable IDs, never by comparing a disk number to
        // a local order. Moving all common parents behind disk-only children
        // would invert their DAG. Incomparable suffixes prefer the live endpoint.
        std::unordered_map<std::string_view, std::size_t> disk_position;
        if (disk) for (std::size_t i = 0; i < disk->records.size(); ++i)
            disk_position.emplace(disk->records[i].id, i);
        auto append = [&](auto&& r) {
            if (r.id == id_) return;
            if (survivors.records.size() == store_.max_records_)
                throw CheckpointFailure(Reason::Capacity, "DELETE survivors exceed Responses capacity");
            survivors.records.push_back(std::forward<decltype(r)>(r));
        };
        std::size_t di = 0, li = 0;
        if (live) for (std::size_t i = 0; i < live->records.size(); ++i) {
            auto anchor = disk_position.find(live->records[i].id);
            if (anchor == disk_position.end()) continue;
            if (anchor->second < di) return {.reason = Reason::StaleRevision};
            while (di < anchor->second) append(disk->records[di++]);
            while (li <= i) append(std::move(live->records[li++]));
            ++di;
        }
        if (disk) while (di < disk->records.size()) append(disk->records[di++]);
        if (live) while (li < live->records.size()) append(std::move(live->records[li++]));
        if (survivors.records.empty()) return {.found = true};
        survivors.latest_response_id = survivors.records.back().id;
        // When deleting the endpoint, only the Engine knows whether a survivor
        // has a genuine native owner. The service tries it and falls back only
        // for typed native absence, never for capacity or transient failure.
        survivors.replay_only = (live && live->replay_only && live->latest_response_id == survivors.latest_response_id) ||
            (disk && disk->replay_only && disk->latest_response_id == survivors.latest_response_id);
        for (std::size_t i = 0; i < survivors.records.size(); ++i)
            survivors.records[i].publication_order = i + 1;
        if (auto r = stage_locked(survivors, true); r != Reason::None) return {.reason = r};
        return {.found = true, .survivors = std::move(survivors)};
    }
    runtime::DurablePublicationResult commit(bool replay,
        const std::function<runtime::DurablePublicationResult()>& publish) override {
        std::lock_guard lock(store_.mutex_);
        if (auto r = check_locked(); r != Reason::None) return {Export::Stale, r};
        OpenAIResponsesStore next(store_.max_records_, store_.max_bytes_);
        if (auto r = replacement_locked(next, replay); r != Reason::None) return {Export::Refused, r};
        auto result = publish();
        if (result.state == Export::Exported && result.reason == Reason::None) adopt_locked(next);
        return result;
    }
};

void OpenAIResponsesStore::bind_checkpoints(SessionCheckpointBindings& b) {
    b.snapshot = [this](auto session) {
        std::lock_guard lock(mutex_);
        return snapshot_locked(session);
    };
    b.latest_tag = [this](auto session) -> std::optional<SessionCheckpointBindings::OrderedTag> {
        std::lock_guard lock(mutex_);
        auto* e = latest_locked(session);
        if (!e || !e->engine_order || e->replay_only) return {};
        return SessionCheckpointBindings::OrderedTag{e->response->id, e->engine_order};
    };
    b.session_digests = [this] {
        std::lock_guard lock(mutex_);
        std::set<std::string> sessions;
        for (const auto& [id, e] : records_)
            if (e.response->client_session_sha256) sessions.insert(*e.response->client_session_sha256);
        return std::vector<std::string>(sessions.begin(), sessions.end());
    };
    b.publication = [this](auto session, auto id) {
        std::lock_guard lock(mutex_);
        auto* e = latest_locked(session);
        if (e && e->response->id == id && !e->replay_only) return CheckpointResponsePublication::Stored;
        const auto revision = revisions_.find(std::string(session));
        return revision != revisions_.end() && revision->second.publishing.contains(std::string(id))
            ? CheckpointResponsePublication::Publishing : CheckpointResponsePublication::Absent;
    };
    b.begin_restore = [this](auto s) { return std::make_unique<CheckpointDAG>(*this, s); };
    b.begin_delete = [this](auto s, auto id) { return std::make_unique<CheckpointDAG>(*this, s, id); };
}

} // namespace ninfer::serve
